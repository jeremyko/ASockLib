// Regression tests for all platforms (windows, linux, macOS).
//
// asocktest.cpp checks the normal send/receive only. The tests here check abnormal
// situations : malformed packets, disconnection by the peer, functions called within
// a callback, stop/restart, reconnect and resource leaks.
// Tests for one platform only are at the end of this file.
//
// Some defects crash or hang the process instead of failing an assertion. To run
// a single test : regressiontest --gtest_filter=*.RestartServer

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#define ASOCK_CHECK_SENDDATA 1 // check it in release builds too
#include "asock/asock_tcp_client.hpp"
#include "asock/asock_tcp_server.hpp"
#include "asock/asock_udp_client.hpp"
#include "asock/asock_udp_server.hpp"
#include "asock/asock_ipc_client.hpp"
#include "asock/asock_ipc_server.hpp"

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace {

using asock::Context;
using asock::ASockTcpClient;
using asock::ASockTcpServer;
using asock::ASockUdpClient;
using asock::ASockUdpServer;
using asock::ASockIpcClient;
using asock::ASockIpcServer;

const char* const LOCAL_IP = "127.0.0.1";

////////////////////////////////////////////////////////////////////////////////
// platform differences
////////////////////////////////////////////////////////////////////////////////
#ifdef _WIN32
typedef SOCKET Socket;
const Socket NO_SOCKET = INVALID_SOCKET;

void CloseSocket(Socket sock) { closesocket(sock); }
bool IsRecvTimeout() { return WSAGetLastError() == WSAETIMEDOUT; }
void SetRecvTimeout(Socket sock, int timeout_ms) {
    const DWORD timeout = static_cast<DWORD>(timeout_ms);
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
}
void DisableSigPipe(Socket) {}
bool FileExists(const std::string& path) {
    return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}
void RemoveFile(const std::string& path) { DeleteFileA(path.c_str()); }
int ProcessId() { return static_cast<int>(GetCurrentProcessId()); }
int CountOpenHandles() {
    DWORD cnt = 0;
    GetProcessHandleCount(GetCurrentProcess(), &cnt);
    return static_cast<int>(cnt);
}
bool StartNetwork() {
    WSADATA wsa_data;
    return WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0;
}
void StopNetwork() { WSACleanup(); }
#else
typedef int Socket;
const Socket NO_SOCKET = -1;

void CloseSocket(Socket sock) { close(sock); }
bool IsRecvTimeout() { return errno == EAGAIN || errno == EWOULDBLOCK; }
void SetRecvTimeout(Socket sock, int timeout_ms) {
    struct timeval timeout;
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
}
// For the sockets of this file only : the library must handle SIGPIPE by itself.
void DisableSigPipe(Socket sock) {
#ifdef SO_NOSIGPIPE
    int opt_on = 1;
    setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &opt_on, sizeof(opt_on));
#else
    (void)sock;
#endif
}
bool FileExists(const std::string& path) {
    struct stat file_stat;
    return stat(path.c_str(), &file_stat) == 0;
}
void RemoveFile(const std::string& path) { unlink(path.c_str()); }
int ProcessId() { return static_cast<int>(getpid()); }
int CountOpenHandles() {
    int cnt = 0;
    for (int fd = 0; fd < 1024; fd++) {
        if (fcntl(fd, F_GETFD) != -1) {
            cnt++;
        }
    }
    return cnt;
}
bool StartNetwork() { return true; }
void StopNetwork() {}
#endif

#ifdef MSG_NOSIGNAL
const int RAW_SEND_FLAGS = MSG_NOSIGNAL;
#else
const int RAW_SEND_FLAGS = 0;
#endif

////////////////////////////////////////////////////////////////////////////////
// helpers
////////////////////////////////////////////////////////////////////////////////
void SleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool WaitFor(const std::function<bool()>& condition, int timeout_ms = 5000) {
    for (int waited = 0; waited < timeout_ms; waited += 10) {
        if (condition()) {
            return true;
        }
        SleepMs(10);
    }
    return condition();
}

long long ElapsedMs(const std::function<void()>& func) {
    const auto start = std::chrono::steady_clock::now();
    func();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
}

sockaddr_in LocalAddr(int port) {
    sockaddr_in addr;
    memset(&addr, 0x00, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<unsigned short>(port));
    inet_pton(AF_INET, LOCAL_IP, &addr.sin_addr);
    return addr;
}

// A port that nobody uses now. It is below the range that the system uses for
// outgoing connections : otherwise a client might take it before the server does.
unsigned short FreePort(int type = SOCK_STREAM) {
    static int offset = (ProcessId() % 10000 * 137) % 10000;
    for (int i = 0; i < 10000; i++) {
        offset = (offset + 1) % 10000;
        const int port = 20000 + offset;
        const sockaddr_in addr = LocalAddr(port);
        Socket sock = socket(AF_INET, type, 0);
        const bool is_free = bind(sock, (const sockaddr*)&addr, sizeof(addr)) == 0;
        CloseSocket(sock);
        if (is_free) {
            return static_cast<unsigned short>(port);
        }
    }
    ADD_FAILURE() << "no free port";
    return 0;
}

// A packet as the library sends it : 4 bytes header (big endian) + user data
std::string MakeHeader(unsigned long len) {
    std::string header;
    for (int shift = 24; shift >= 0; shift -= 8) {
        header += static_cast<char>((len >> shift) & 0xFF);
    }
    return header;
}
std::string MakePacket(const std::string& data) {
    return MakeHeader(static_cast<unsigned long>(data.length())) + data;
}

////////////////////////////////////////////////////////////////////////////////
// A plain socket : the peer that does not behave as the library does.
////////////////////////////////////////////////////////////////////////////////
class RawSocket {
  public:
    explicit RawSocket(Socket sock = NO_SOCKET) : sock_(sock) {}
    ~RawSocket() { Close(); }
    RawSocket(const RawSocket&) = delete;
    RawSocket& operator=(const RawSocket&) = delete;

    bool Connect(int port, int type = SOCK_STREAM) {
        Close();
        sock_ = socket(AF_INET, type, 0);
        DisableSigPipe(sock_);
        const sockaddr_in addr = LocalAddr(port);
        return connect(sock_, (const sockaddr*)&addr, sizeof(addr)) == 0;
    }
    bool Listen(int port) {
        Close();
        sock_ = socket(AF_INET, SOCK_STREAM, 0);
        const sockaddr_in addr = LocalAddr(port);
        return bind(sock_, (const sockaddr*)&addr, sizeof(addr)) == 0 &&
               listen(sock_, 5) == 0;
    }
    Socket Accept() { return accept(sock_, NULL, NULL); }
    void Send(const std::string& data) {
        const auto result = send(sock_, data.data(), static_cast<int>(data.length()),
                                 RAW_SEND_FLAGS);
        (void)result;
    }
    int Recv(char* buffer, int len, int timeout_ms) {
        SetRecvTimeout(sock_, timeout_ms);
        return static_cast<int>(recv(sock_, buffer, len, 0));
    }
    // Did the peer close this connection? (data is not expected)
    bool IsClosedByPeer(int timeout_ms) {
        char ch;
        const int result = Recv(&ch, 1, timeout_ms);
        return result == 0 ||
               (result < 0 && !IsRecvTimeout());
    }
    void Close() {
        if (sock_ != NO_SOCKET) {
            CloseSocket(sock_);
            sock_ = NO_SOCKET;
        }
    }
    // The peer gets a connection reset error
    void CloseHard() {
        struct linger option;
        option.l_onoff = 1;
        option.l_linger = 0;
        setsockopt(sock_, SOL_SOCKET, SO_LINGER, (const char*)&option, sizeof(option));
        Close();
    }
  private:
    Socket sock_;
};

// Different content for every packet
std::string MakePattern(size_t index, size_t len) {
    std::string data(len, '\0');
    for (size_t i = 0; i < len; i++) {
        data[i] = static_cast<char>('a' + (index * 7 + i) % 26);
    }
    return data;
}

////////////////////////////////////////////////////////////////////////////////
struct TcpEchoServer {
    // The server must be the last member : it is destroyed first.
    std::atomic<size_t> recv_cnt{0};
    ASockTcpServer server;

    TcpEchoServer() {
        server.SetCbOnRecvedCompletePacket(
            [this](Context* ctx_ptr, const char* data, size_t len) {
                recv_cnt++;
                return server.SendData(ctx_ptr, data, len);
            });
    }
    bool Run(int port) { return server.RunTcpServer(LOCAL_IP, port); }
};

// Does the echo server on this port still serve a new client?
bool IsServing(int port) {
    std::atomic<int> recv_cnt{0};
    ASockTcpClient client;
    client.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        recv_cnt++;
        return true;
    });
    if (!client.InitTcpClient(LOCAL_IP, static_cast<unsigned short>(port), 2)) {
        return false;
    }
    client.SendToServer("hi", 2);
    const bool is_ok = WaitFor([&] { return recv_cnt == 1; });
    client.Disconnect();
    return is_ok;
}

////////////////////////////////////////////////////////////////////////////////
class RegressionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        ASSERT_TRUE(StartNetwork());
        ipc_path_ = "asock.regression." + std::to_string(ProcessId()) + ".ipc";
        RemoveFile(ipc_path_);
    }
    void TearDown() override {
        RemoveFile(ipc_path_);
        StopNetwork();
    }
    bool IpcFileExists() const { return FileExists(ipc_path_); }
    // A TCP server must survive this header, and disconnect the sender.
    static void CheckBadHeader(const std::string& header) {
        const int port = FreePort();
        TcpEchoServer echo;
        ASSERT_TRUE(echo.Run(port));
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send(header);
        EXPECT_TRUE(peer.IsClosedByPeer(2000));
        EXPECT_EQ(echo.recv_cnt, 0u);
        EXPECT_TRUE(IsServing(port));
        echo.server.StopServer();
    }
    std::string ipc_path_;
};

////////////////////////////////////////////////////////////////////////////////
// normal send / receive
////////////////////////////////////////////////////////////////////////////////
TEST_F(RegressionTest, TcpEcho) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.Run(port));
    EXPECT_TRUE(IsServing(port));
    echo.server.StopServer();
}

TEST_F(RegressionTest, UdpEcho) {
    const unsigned short port = FreePort(SOCK_DGRAM);
    std::atomic<int> recv_cnt{0};
    ASockUdpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        return server.SendData(ctx_ptr, data, len);
    });
    ASSERT_TRUE(server.RunUdpServer(LOCAL_IP, port, 2048));
    ASockUdpClient client;
    client.SetCbOnRecvedCompletePacket([&](Context*, const char* data, size_t len) {
        if (std::string(data, len) == "hello") {
            recv_cnt++;
        }
        return true;
    });
    ASSERT_TRUE(client.InitUdpClient(LOCAL_IP, port, 2048));
    for (int i = 0; i < 100; i++) {
        EXPECT_TRUE(client.SendToServer("hello", 5));
        SleepMs(1);
    }
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 100; }));
    client.Disconnect();
    server.StopServer();
}

TEST_F(RegressionTest, IpcEcho) {
    std::atomic<int> recv_cnt{0};
    ASockIpcServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        return server.SendData(ctx_ptr, data, len);
    });
    ASSERT_TRUE(server.RunIpcServer(ipc_path_.c_str()));
    ASockIpcClient client;
    client.SetCbOnRecvedCompletePacket([&](Context*, const char* data, size_t len) {
        if (std::string(data, len) == "hello") {
            recv_cnt++;
        }
        return true;
    });
    ASSERT_TRUE(client.InitIpcClient(ipc_path_.c_str()));
    for (int i = 0; i < 300; i++) {
        EXPECT_TRUE(client.SendToServer("hello", 5));
    }
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 300; }));
    client.Disconnect();
    server.StopServer();
    EXPECT_FALSE(IpcFileExists());
}

// Packets larger than the initial buffer : the order and the contents are kept.
TEST_F(RegressionTest, PacketsLargerThanBuffer) {
    const unsigned short port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.Run(port));
    std::mutex lock;
    std::vector<std::string> received;
    std::vector<std::string> sent;
    ASockTcpClient client;
    client.SetCbOnRecvedCompletePacket([&](Context*, const char* data, size_t len) {
        std::lock_guard<std::mutex> guard(lock);
        received.emplace_back(data, len);
        return true;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    for (int i = 0; i < 200; i++) {
        sent.emplace_back((i * 7919) % 200000 + 1, static_cast<char>('a' + i % 26));
        EXPECT_TRUE(client.SendToServer(sent.back().data(), sent.back().length()));
    }
    EXPECT_TRUE(WaitFor([&] {
        std::lock_guard<std::mutex> guard(lock);
        return received.size() == sent.size();
    }, 25000));
    client.Disconnect();
    echo.server.StopServer();
    EXPECT_TRUE(received == sent);
}

// The peer reads late : the client queues the data and sends it later.
// All bytes are compared, including the header.
TEST_F(RegressionTest, ClientPendingSend) {
    const unsigned short port = FreePort();
    const int packet_cnt = 100;
    const std::string data(100000, 'k');
    const std::string packet = MakePacket(data);
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    ASockTcpClient client;
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    for (int i = 0; i < packet_cnt; i++) {
        EXPECT_TRUE(client.SendToServer(data.data(), data.length()));
    }
    SleepMs(100);
    std::string received;
    std::vector<char> buffer(65536);
    while (received.length() < packet.length() * packet_cnt) {
        const int len = peer.Recv(buffer.data(), static_cast<int>(buffer.size()), 3000);
        ASSERT_GT(len, 0);
        received.append(buffer.data(), len);
    }
    int mismatch_cnt = 0;
    for (int i = 0; i < packet_cnt; i++) {
        if (received.compare(i * packet.length(), packet.length(), packet) != 0) {
            mismatch_cnt++;
        }
    }
    EXPECT_EQ(mismatch_cnt, 0);
    client.Disconnect();
}

// The clients close the connection right after sending.
TEST_F(RegressionTest, LastPacketBeforeClose) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.Run(port));
    for (int i = 0; i < 50; i++) {
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send(MakePacket("hello"));
    }
    EXPECT_TRUE(WaitFor([&] { return echo.recv_cnt == 50; }));
    echo.server.StopServer();
}

////////////////////////////////////////////////////////////////////////////////
// malformed data
////////////////////////////////////////////////////////////////////////////////
// Must be refused before the memory is allocated (see SetMaxPacketLen)
TEST_F(RegressionTest, HeaderTooLargeLength) {
    CheckBadHeader(MakeHeader(asock::DEFAULT_MAX_PACKET_LEN + 1));
}

// -1 as a signed number. Adding the header size must not overflow.
TEST_F(RegressionTest, HeaderAllBitsSet) { CheckBadHeader("\xFF\xFF\xFF\xFF"); }

// Former versions sent the length as 10 bytes of text : such a peer is disconnected,
// its data must not be misinterpreted.
TEST_F(RegressionTest, HeaderOfFormerVersion) {
    for (const char* digits : {"0", "5", "1400", "999999999"}) {
        std::string packet = digits;
        packet.resize(10, '\0');
        CheckBadHeader(packet + "hello");
    }
}

TEST_F(RegressionTest, MaxPacketLenIsExact) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.SetMaxPacketLen(300));
    ASSERT_TRUE(echo.Run(port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(MakePacket(std::string(300, 'a')));
    ASSERT_TRUE(WaitFor([&] { return echo.recv_cnt == 1; }));
    RawSocket other_peer;
    ASSERT_TRUE(other_peer.Connect(port));
    other_peer.Send(MakePacket(std::string(301, 'a')));
    EXPECT_TRUE(other_peer.IsClosedByPeer(2000));
    EXPECT_EQ(echo.recv_cnt, 1u);
    echo.server.StopServer();
}

// Even the header arrives in pieces
TEST_F(RegressionTest, PacketArrivesByteByByte) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.Run(port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    const std::string packets = MakePacket("hello") + MakePacket("") + MakePacket("bye");
    for (char ch : packets) {
        peer.Send(std::string(1, ch));
        SleepMs(5);
    }
    ASSERT_TRUE(WaitFor([&] { return echo.recv_cnt == 3; }));
    std::string received;
    char buffer[100];
    while (received.length() < packets.length()) {
        const int len = peer.Recv(buffer, sizeof(buffer), 3000);
        ASSERT_GT(len, 0);
        received.append(buffer, len);
    }
    EXPECT_TRUE(received == packets);
    echo.server.StopServer();
}

TEST_F(RegressionTest, UdpMalformedDatagrams) {
    const int port = FreePort(SOCK_DGRAM);
    std::atomic<size_t> recv_cnt{0};
    std::atomic<size_t> recv_len{0};
    ASockUdpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t len) {
        recv_len = len;
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(server.RunUdpServer(LOCAL_IP, port, 64));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port, SOCK_DGRAM));
    peer.Send("x");                               // shorter than the header
    peer.Send("");                                // empty
    peer.Send(MakePacket(std::string(490, 'z'))); // larger than the buffer
    peer.Send(MakeHeader(5));                     // no data
    peer.Send(MakeHeader(1) + "ab");              // more data than the header says
    peer.Send("\xFF\xFF\xFF\xFF");
    SleepMs(300);
    EXPECT_EQ(recv_cnt, 0u);
    peer.Send(MakePacket("ok"));                  // the server is still working
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 1; }));
    EXPECT_EQ(recv_len, 2u);
    server.StopServer();
}

// Replying to a closed port must not stop the udp server (windows : WSAECONNRESET)
TEST_F(RegressionTest, UdpPeerDisappears) {
    const int port = FreePort(SOCK_DGRAM);
    std::atomic<int> recv_cnt{0};
    ASockUdpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        recv_cnt++;
        SleepMs(20); // the peer is closed meanwhile
        return server.SendData(ctx_ptr, data, len);
    });
    ASSERT_TRUE(server.RunUdpServer(LOCAL_IP, port, 1024));
    for (int i = 0; i < 10; i++) {
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port, SOCK_DGRAM));
        peer.Send(MakePacket("a"));
        peer.Close();
        SleepMs(40);
    }
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 10; }));
    EXPECT_TRUE(server.IsServerRunning());
    server.StopServer();
}

// Many datagrams are waiting, some of them are invalid. The callback gets the data in the receive
// buffer : it must not change before the callback has returned.
TEST_F(RegressionTest, UdpBurst) {
    const size_t DATAGRAM_CNT = 100;
    const int port = FreePort(SOCK_DGRAM);
    std::atomic<bool> is_all_sent{false};
    std::atomic<size_t> recv_cnt{0};
    std::vector<std::string> recved; // the callbacks are invoked one after another
    std::set<std::thread::id> thread_ids;
    ASockUdpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        recved.push_back(std::string(data, len));
        thread_ids.insert(std::this_thread::get_id());
        EXPECT_TRUE(server.SendData(ctx_ptr, data, len));
        WaitFor([&] { return is_all_sent.load(); });
        EXPECT_TRUE(std::string(data, len) == recved.back());
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(server.SetSocketBufferSize(0, 1024 * 1024));
    ASSERT_TRUE(server.SetServerThreadCount(4)); // no effect
    ASSERT_TRUE(server.RunUdpServer(LOCAL_IP, port, 1024));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port, SOCK_DGRAM));
    std::vector<std::string> sent;
    for (size_t i = 0; i < DATAGRAM_CNT; i++) {
        sent.push_back(MakePattern(i, (i * 137) % 600)); // the first one has no data
        peer.Send(MakePacket(sent.back()));
        if (i % 10 == 0) {
            peer.Send("x");
        }
    }
    is_all_sent = true;
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == DATAGRAM_CNT; }));
    char buffer[1024];
    for (const std::string& data : sent) {
        const int len = peer.Recv(buffer, sizeof(buffer), 3000);
        ASSERT_GT(len, 0);
        ASSERT_TRUE(std::string(buffer, len) == MakePacket(data));
    }
    server.StopServer();
    EXPECT_TRUE(recved == sent);
    EXPECT_EQ(thread_ids.size(), 1u);
}

// There is always one more datagram.
TEST_F(RegressionTest, UdpStopServerUnderLoad) {
    const int port = FreePort(SOCK_DGRAM);
    std::atomic<int> recv_cnt{0};
    ASockUdpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        recv_cnt++;
        return server.SendData(ctx_ptr, data, len);
    });
    ASSERT_TRUE(server.RunUdpServer(LOCAL_IP, port, 1024));
    std::atomic<bool> is_stop{false};
    std::vector<std::thread> senders;
    for (int i = 0; i < 2; i++) {
        senders.push_back(std::thread([&] {
            RawSocket peer;
            EXPECT_TRUE(peer.Connect(port, SOCK_DGRAM));
            while (!is_stop) {
                peer.Send(MakePacket("x"));
            }
        }));
    }
    EXPECT_TRUE(WaitFor([&] { return recv_cnt > 1000; }));
    EXPECT_LT(ElapsedMs([&] { server.StopServer(); }), 2000);
    const int stopped_cnt = recv_cnt;
    SleepMs(100);
    EXPECT_EQ(recv_cnt, stopped_cnt);
    is_stop = true;
    for (std::thread& sender : senders) {
        sender.join();
    }
}

// The data must stay usable until the callback has returned.
TEST_F(RegressionTest, UdpDisconnectInCallback) {
    const std::string answer(1000, 'd');
    const unsigned short port = FreePort(SOCK_DGRAM);
    ASockUdpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
        return server.SendData(ctx_ptr, answer.data(), answer.length()) &&
               server.SendData(ctx_ptr, answer.data(), answer.length());
    });
    ASSERT_TRUE(server.RunUdpServer(LOCAL_IP, port, 1024));
    std::atomic<int> recv_cnt{0};
    ASockUdpClient client;
    client.SetCbOnRecvedCompletePacket([&](Context*, const char* data, size_t len) {
        client.Disconnect();
        SleepMs(20);
        EXPECT_TRUE(std::string(data, len) == answer);
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(client.InitUdpClient(LOCAL_IP, port, 1024));
    EXPECT_TRUE(client.SendToServer("x", 1));
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 1; }));
    EXPECT_FALSE(client.SendToServer("x", 1));
    client.Disconnect();
    EXPECT_EQ(recv_cnt, 1);
    server.StopServer();
}

// The other datagrams that are waiting must not be handled any more.
TEST_F(RegressionTest, UdpStopServerInCallback) {
    const int port = FreePort(SOCK_DGRAM);
    std::atomic<bool> is_all_sent{false};
    std::atomic<int> recv_cnt{0};
    ASockUdpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        WaitFor([&] { return is_all_sent.load(); });
        if (++recv_cnt == 5) {
            server.StopServer();
        }
        return true;
    });
    ASSERT_TRUE(server.RunUdpServer(LOCAL_IP, port, 1024));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port, SOCK_DGRAM));
    for (int i = 0; i < 20; i++) {
        peer.Send(MakePacket("x"));
    }
    is_all_sent = true;
    EXPECT_TRUE(WaitFor([&] { return !server.IsServerRunning(); }));
    SleepMs(100);
    EXPECT_EQ(recv_cnt, 5);
    server.StopServer();
}

#if defined(__linux__)
// The system reports only once that nobody has received the former datagram.
TEST_F(RegressionTest, UdpSendErrorIsReported) {
    std::atomic<bool> is_in_callback{false};
    std::atomic<bool> is_done{false};
    const unsigned short port = FreePort(SOCK_DGRAM);
    ASockUdpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        return server.SendData(ctx_ptr, data, len);
    });
    ASSERT_TRUE(server.RunUdpServer(LOCAL_IP, port, 1024));
    ASockUdpClient client;
    client.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        is_in_callback = true;
        WaitFor([&] { return is_done.load(); }); // otherwise this thread gets the error
        return true;
    });
    ASSERT_TRUE(client.InitUdpClient(LOCAL_IP, port, 1024));
    EXPECT_TRUE(client.SendToServer("x", 1));
    EXPECT_TRUE(WaitFor([&] { return is_in_callback.load(); }));
    server.StopServer();
    EXPECT_TRUE(client.SendToServer("x", 1));
    EXPECT_FALSE(client.SendToServer("x", 1));
    EXPECT_EQ(client.GetLastErrMsg(), "send error [Connection refused]");
    EXPECT_TRUE(client.SendToServer("x", 1));
    is_done = true;
    client.Disconnect();
}
#endif

////////////////////////////////////////////////////////////////////////////////
// server start / stop
////////////////////////////////////////////////////////////////////////////////
TEST_F(RegressionTest, StopServerClosesClients) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.Run(port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return echo.server.GetCountOfClients() == 1; }));
    SleepMs(50);
    EXPECT_LT(ElapsedMs([&] { echo.server.StopServer(); }), 3000);
    EXPECT_TRUE(peer.IsClosedByPeer(1000));
}

// 20MB is being sent to a client that does not read
TEST_F(RegressionTest, StopServerWhileSending) {
    const int port = FreePort();
    const std::string data(100000, 'p');
    std::atomic<int> sent_cnt{0};
    ASockTcpServer server;
    server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        for (int i = 0; i < 200; i++) {
            if (server.SendData(ctx_ptr, data.data(), data.length())) {
                sent_cnt++;
            }
        }
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    EXPECT_TRUE(WaitFor([&] { return sent_cnt == 200; }));
    EXPECT_LT(ElapsedMs([&] { server.StopServer(); }), 3000);
}

TEST_F(RegressionTest, StopServerNeverRun) {
    const int before = CountOpenHandles();
    {
        ASockTcpServer server;
        server.StopServer();
    }
    EXPECT_EQ(CountOpenHandles(), before);
}

TEST_F(RegressionTest, DestroyServerWithoutStop) {
    const int port = FreePort();
    RawSocket peer;
    {
        TcpEchoServer echo;
        ASSERT_TRUE(echo.Run(port));
        ASSERT_TRUE(peer.Connect(port));
        SleepMs(50);
    }
    EXPECT_TRUE(peer.IsClosedByPeer(1000));
}

TEST_F(RegressionTest, RestartServer) {
    const int port = FreePort();
    TcpEchoServer echo;
    for (int i = 0; i < 5; i++) {
        ASSERT_TRUE(echo.Run(port));
        EXPECT_TRUE(IsServing(port));
        echo.server.StopServer();
        EXPECT_FALSE(echo.server.IsServerRunning());
    }
}

TEST_F(RegressionTest, StopServerInCallback) {
    const int port = FreePort();
    ASockTcpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        server.StopServer();
        return true;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(MakePacket("h"));
    EXPECT_TRUE(WaitFor([&] { return !server.IsServerRunning(); }));
    server.StopServer();
}

// The clients are still connected, and data is waiting. But the user is not told about anything any
// more : received data, sent data, closed connections.
TEST_F(RegressionTest, NoCallbacksAfterStopServerInCallback) {
    const int port = FreePort();
    const std::string data(100000, 'p');
    std::atomic<int> recv_cnt{0};
    std::atomic<int> other_cnt{0};
    ASockTcpServer server;
    server.SetMaxPendingSendSize(1000000);
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
        recv_cnt++;
        while (server.SendData(ctx_ptr, data.data(), data.length())) {
        }
        server.StopServer();
        return true;
    });
    server.SetCbOnSendReady([&](Context*) { other_cnt++; });
    server.SetCbOnClientDisconnected([&](Context*) { other_cnt++; });
    for (int i = 0; i < 2; i++) { // the server can be run again
        recv_cnt = 0;
        ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
        RawSocket peer;
        RawSocket other_peer;
        ASSERT_TRUE(peer.Connect(port));
        ASSERT_TRUE(other_peer.Connect(port));
        ASSERT_TRUE(WaitFor([&] { return server.GetCountOfClients() == 2; }));
        peer.Send(MakePacket("x"));
        EXPECT_TRUE(WaitFor([&] { return !server.IsServerRunning(); }));
        SleepMs(50);
        other_peer.Send(MakePacket("x"));
        peer.Send(MakePacket("x"));
        std::vector<char> buffer(100000);
        while (peer.Recv(buffer.data(), static_cast<int>(buffer.size()), 200) > 0) {
        }
        peer.Close();
        other_peer.Close();
        SleepMs(100);
        EXPECT_EQ(recv_cnt, 1);
        EXPECT_EQ(other_cnt, 0);
        EXPECT_LT(ElapsedMs([&] { server.StopServer(); }), 3000);
    }
}

TEST_F(RegressionTest, StopServerInConnectedCallback) {
    const int port = FreePort();
    std::atomic<int> recv_cnt{0};
    ASockTcpServer server;
    server.SetCbOnClientConnected([&](Context*) { server.StopServer(); });
    server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    EXPECT_TRUE(WaitFor([&] { return !server.IsServerRunning(); }));
    peer.Send(MakePacket("x"));
    SleepMs(100);
    EXPECT_EQ(recv_cnt, 0);
    server.StopServer();
    EXPECT_TRUE(peer.IsClosedByPeer(1000));
}

// The server object can be used again after a failure
TEST_F(RegressionTest, RunServerAfterBindFailure) {
    const int used_port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(used_port));
    const int port = FreePort();
    TcpEchoServer echo;
    EXPECT_FALSE(echo.Run(used_port));
    ASSERT_TRUE(echo.Run(port));
    EXPECT_TRUE(IsServing(port));
    echo.server.StopServer();
}

TEST_F(RegressionTest, TwoServersOnSamePort) {
    const int port = FreePort();
    TcpEchoServer first;
    TcpEchoServer second;
    ASSERT_TRUE(first.Run(port));
    EXPECT_FALSE(second.Run(port));
    EXPECT_TRUE(IsServing(port));
    first.server.StopServer();
}

////////////////////////////////////////////////////////////////////////////////
// client connect / disconnect
////////////////////////////////////////////////////////////////////////////////
TEST_F(RegressionTest, DisconnectInDisconnectedCallback) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    std::atomic<int> disconnected_cnt{0};
    ASockTcpClient client;
    client.SetCbOnDisconnectedFromServer([&] {
        client.Disconnect();
        disconnected_cnt++;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    peer.Close();
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }));
}

// The packets received after Disconnect() are not delivered
TEST_F(RegressionTest, DisconnectInReceiveCallback) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    std::atomic<int> recv_cnt{0};
    ASockTcpClient client;
    client.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        recv_cnt++;
        client.Disconnect();
        return true;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    peer.Send(MakePacket("a") + MakePacket("b"));
    EXPECT_TRUE(WaitFor([&] { return recv_cnt >= 1; }));
    SleepMs(100);
    EXPECT_EQ(recv_cnt, 1);
    EXPECT_FALSE(client.IsConnected());
}

TEST_F(RegressionTest, DisconnectByTwoThreads) {
    const unsigned short port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.Run(port));
    for (int i = 0; i < 50; i++) {
        ASockTcpClient client;
        ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
        std::thread first([&] { client.Disconnect(); });
        std::thread second([&] { client.Disconnect(); });
        first.join();
        second.join();
    }
    echo.server.StopServer();
}

// The first server closes the connection in the middle of a packet.
TEST_F(RegressionTest, Reconnect) {
    const unsigned short first_port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(first_port));
    const unsigned short second_port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.Run(second_port));

    std::atomic<int> disconnected_cnt{0};
    std::atomic<int> recv_cnt{0};
    ASockTcpClient client;
    client.SetCbOnDisconnectedFromServer([&] { disconnected_cnt++; });
    client.SetCbOnRecvedCompletePacket([&](Context*, const char* data, size_t len) {
        EXPECT_EQ(std::string(data, len), "hello");
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, first_port));
    RawSocket peer(listener.Accept());
    peer.Send(MakeHeader(50) + "abc");
    SleepMs(50);
    peer.Close();
    ASSERT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }));
    EXPECT_FALSE(client.IsConnected());

    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, second_port));
    EXPECT_TRUE(client.SendToServer("hello", 5));
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 1; }));
    client.Disconnect();
    echo.server.StopServer();
}

TEST_F(RegressionTest, ConnectionReset) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    std::atomic<int> disconnected_cnt{0};
    ASockTcpClient client;
    client.SetCbOnDisconnectedFromServer([&] { disconnected_cnt++; });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    peer.CloseHard();
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }));
    EXPECT_FALSE(client.IsConnected());
    client.Disconnect();
}

// SendToServer() fails before the client thread knows about the disconnection :
// the disconnected callback must be invoked exactly once.
TEST_F(RegressionTest, CallbackAfterSendFailure) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    std::atomic<int> disconnected_cnt{0};
    std::atomic<int> recv_cnt{0};
    ASockTcpClient client;
    client.SetCbOnDisconnectedFromServer([&] { disconnected_cnt++; });
    client.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        recv_cnt++;
        SleepMs(600); // keeps the client thread busy
        return true;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    peer.Send(MakePacket("a"));
    ASSERT_TRUE(WaitFor([&] { return recv_cnt == 1; }));
    peer.CloseHard();
    SleepMs(100);
    bool is_failed = false;
    for (int i = 0; i < 5 && !is_failed; i++) {
        is_failed = !client.SendToServer("x", 1);
        SleepMs(10);
    }
    EXPECT_TRUE(is_failed);
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }, 2000));
    EXPECT_FALSE(client.IsConnected());
    client.Disconnect();
    EXPECT_EQ(disconnected_cnt, 1);
}

// 192.0.2.1 (TEST-NET-1) is reserved for documentation : nobody answers.
TEST_F(RegressionTest, ConnectTimeout) {
    ASockTcpClient client;
    EXPECT_FALSE(client.InitTcpClient("192.0.2.1", 81, 1));
    EXPECT_FALSE(client.IsConnected());
}

TEST_F(RegressionTest, ConnectRefused) {
    ASockTcpClient client;
    EXPECT_FALSE(client.InitTcpClient(LOCAL_IP, FreePort(), 5));
#ifndef _WIN32
    EXPECT_NE(client.GetLastErrMsg().find(strerror(ECONNREFUSED)), std::string::npos)
        << client.GetLastErrMsg();
#endif
    EXPECT_FALSE(client.IsConnected());
}

////////////////////////////////////////////////////////////////////////////////
// ipc socket file
////////////////////////////////////////////////////////////////////////////////
// The second server must fail, and must not remove the file of the first one.
TEST_F(RegressionTest, TwoIpcServersOnSamePath) {
    ASockIpcServer first;
    ASSERT_TRUE(first.RunIpcServer(ipc_path_.c_str()));
    {
        ASockIpcServer second;
        EXPECT_FALSE(second.RunIpcServer(ipc_path_.c_str()));
    }
    EXPECT_TRUE(IpcFileExists());
    ASockIpcClient client;
    EXPECT_TRUE(client.InitIpcClient(ipc_path_.c_str()));
    client.Disconnect();
    first.StopServer();
}

// The file was left by a crashed server
TEST_F(RegressionTest, StaleIpcFile) {
    Socket sock = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr;
    memset(&addr, 0x00, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", ipc_path_.c_str());
    ASSERT_EQ(bind(sock, (const sockaddr*)&addr, sizeof(addr)), 0);
    CloseSocket(sock);
    ASSERT_TRUE(IpcFileExists());

    ASockIpcServer server;
    EXPECT_TRUE(server.RunIpcServer(ipc_path_.c_str()));
    server.StopServer();
}

////////////////////////////////////////////////////////////////////////////////
// load / resources
////////////////////////////////////////////////////////////////////////////////
// Clients connect and disconnect while other threads send with their contexts.
TEST_F(RegressionTest, ConnectDisconnectWhileSending) {
    const int port = FreePort();
    const int connector_cnt = 3;
    const int connect_per_thread = 100;
    std::atomic<int> connected_cnt{0};
    std::atomic<int> disconnected_cnt{0};
    std::atomic<int> connect_ok_cnt{0};
    std::atomic<bool> is_stop{false};
    std::mutex lock;
    std::vector<Context*> contexts;
    TcpEchoServer echo;
    echo.server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        connected_cnt++;
        std::lock_guard<std::mutex> guard(lock);
        contexts.push_back(ctx_ptr);
    });
    echo.server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; });
    ASSERT_TRUE(echo.server.RunTcpServer(LOCAL_IP, port, 1024, 5));

    std::vector<std::thread> senders;
    for (int i = 0; i < 2; i++) {
        senders.emplace_back([&] {
            const std::string data(20000, 'z');
            while (!is_stop) {
                Context* ctx_ptr = nullptr;
                {
                    std::lock_guard<std::mutex> guard(lock);
                    if (!contexts.empty()) {
                        ctx_ptr = contexts[rand() % contexts.size()];
                    }
                }
                if (ctx_ptr != nullptr) {
                    echo.server.SendData(ctx_ptr, data.data(), data.length());
                }
                SleepMs(1);
            }
        });
    }
    std::vector<std::thread> connectors;
    for (int i = 0; i < connector_cnt; i++) {
        connectors.emplace_back([&] {
            for (int j = 0; j < connect_per_thread; j++) {
                RawSocket peer;
                if (peer.Connect(port)) {
                    connect_ok_cnt++;
                }
                peer.Send(MakePacket("hello"));
                SleepMs(2);
                if (j % 2) {
                    peer.CloseHard();
                }
            }
        });
    }
    for (auto& connector : connectors) {
        connector.join();
    }
    SleepMs(300);
    // The contexts must not be used any more when the server stops.
    is_stop = true;
    for (auto& sender : senders) {
        sender.join();
    }
    EXPECT_EQ(connect_ok_cnt, connector_cnt * connect_per_thread);
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == connected_cnt; }));
    EXPECT_GT(connected_cnt, 0);
    EXPECT_EQ(echo.server.GetCountOfClients(), 0);
    EXPECT_TRUE(IsServing(port));
    echo.server.StopServer();
}

TEST_F(RegressionTest, NoHandleLeak) {
    const int port = FreePort();
    auto run_once = [&] {
        TcpEchoServer echo;
        ASSERT_TRUE(echo.Run(port));
        EXPECT_TRUE(IsServing(port));
        RawSocket peer;
        EXPECT_TRUE(peer.Connect(port));
        SleepMs(20);
        echo.server.StopServer();
    };
    for (int i = 0; i < 3; i++) {
        run_once(); // the system allocates some handles at first
    }
    const int before = CountOpenHandles();
    for (int i = 0; i < 20; i++) {
        run_once();
    }
    EXPECT_LE(CountOpenHandles(), before + 5);
}

////////////////////////////////////////////////////////////////////////////////
// SetSendBatching()
////////////////////////////////////////////////////////////////////////////////
// Receives until the length of expected, or until nothing arrives any more.
std::string RecvAll(RawSocket& peer, size_t len) {
    std::string received;
    std::vector<char> buffer(65536);
    while (received.length() < len) {
        const int recved_len = peer.Recv(buffer.data(), static_cast<int>(buffer.size()), 3000);
        if (recved_len <= 0) {
            break;
        }
        received.append(buffer.data(), recved_len);
    }
    return received;
}

// Two packets arrive together, and the second callback takes long.
// Without batching the first answer does not wait for it.
TEST_F(RegressionTest, SendBatchingIsOptional) {
    for (const bool is_batching : {false, true}) {
        const int port = FreePort();
        ASockTcpServer server;
        server.SetSendBatching(is_batching);
        server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
            if (std::string(data, len) == "slow") {
                SleepMs(700);
            }
            return server.SendData(ctx_ptr, data, len);
        });
        ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        const std::string packets = MakePacket("fast") + MakePacket("slow");
        std::string received;
        const long long first_answer_ms = ElapsedMs([&] {
            peer.Send(packets);
            received = RecvAll(peer, 1);
        });
        if (is_batching) {
            EXPECT_GE(first_answer_ms, 600);
        } else {
            EXPECT_LT(first_answer_ms, 500);
        }
        received += RecvAll(peer, packets.length() - received.length());
        EXPECT_TRUE(received == packets);
        server.StopServer();
    }
}

// Small packets, packets that do not fit in one batch, empty packets.
// The peer reads late, so that the server must also queue the data.
TEST_F(RegressionTest, SendBatchingKeepsOrder) {
    const int port = FreePort();
    TcpEchoServer echo;
    echo.server.SetSendBatching(true);
    ASSERT_TRUE(echo.Run(port));
    std::string packets;
    for (int i = 0; i < 20000; i++) {
        const size_t len = i % 500 == 499 ? 65526 + i % 3 : (i * 7919) % 300;
        packets += MakePacket(std::string(len, static_cast<char>('a' + i % 26)));
    }
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    std::thread sender([&] { peer.Send(packets); });
    SleepMs(300);
    const std::string received = RecvAll(peer, packets.length());
    peer.Close();
    sender.join();
    EXPECT_EQ(received.length(), packets.length());
    EXPECT_TRUE(received == packets);
    echo.server.StopServer();
}

// One callback sends more than one batch can hold, and another thread sends in between.
TEST_F(RegressionTest, SendBatchingWithOtherThread) {
    const int port = FreePort();
    ASockTcpServer server;
    server.SetSendBatching(true);
    std::string expected;
    for (int i = 0; i < 200; i++) {
        expected += MakePacket(std::string(1000, 'a')) + MakePacket("b") + MakePacket("c");
    }
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
        const std::string data(1000, 'a');
        for (int i = 0; i < 200; i++) {
            server.SendData(ctx_ptr, data.data(), data.length());
            std::thread([&] { server.SendData(ctx_ptr, "b", 1); }).join();
            server.SendData(ctx_ptr, "c", 1);
        }
        return true;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(MakePacket("start"));
    const std::string received = RecvAll(peer, expected.length());
    EXPECT_TRUE(received == expected);
    server.StopServer();
}

// The client answers within its callback, and disconnects right after that.
TEST_F(RegressionTest, SendBatchingClientDisconnects) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    ASockTcpClient client;
    client.SetSendBatching(true);
    client.SetCbOnRecvedCompletePacket([&](Context*, const char* data, size_t len) {
        EXPECT_TRUE(client.SendToServer(data, len));
        if (std::string(data, len) == "last") {
            client.Disconnect();
        }
        return true;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    const std::string packets = MakePacket("first") + MakePacket("last");
    peer.Send(packets);
    EXPECT_TRUE(RecvAll(peer, packets.length()) == packets);
    EXPECT_TRUE(peer.IsClosedByPeer(2000));
    // Outside of the callback nothing is collected.
    EXPECT_FALSE(client.IsConnected());
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket next_peer(listener.Accept());
    EXPECT_TRUE(client.SendToServer("now", 3));
    EXPECT_TRUE(RecvAll(next_peer, MakePacket("now").length()) == MakePacket("now"));
    client.Disconnect();
}

// Connections are closed by the peers while answers are collected.
TEST_F(RegressionTest, SendBatchingPeerDisappears) {
    const int port = FreePort();
    TcpEchoServer echo;
    echo.server.SetSendBatching(true);
    ASSERT_TRUE(echo.Run(port));
    std::string packets;
    for (int i = 0; i < 2000; i++) {
        packets += MakePacket("hello");
    }
    for (int i = 0; i < 100; i++) {
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send(packets);
        if (i % 2 == 0) {
            peer.CloseHard();
        }
    }
    EXPECT_TRUE(WaitFor([&] { return echo.server.GetCountOfClients() == 0; }));
    EXPECT_TRUE(IsServing(port));
    echo.server.StopServer();
}

////////////////////////////////////////////////////////////////////////////////
// Sending by connection id
////////////////////////////////////////////////////////////////////////////////
// The Context of a closed connection is used again for a new client. Data for the old
// connection must not reach the new one.
TEST_F(RegressionTest, SendByIdNeverReachesAnotherClient) {
    const int port = FreePort();
    std::mutex lock;
    std::vector<std::pair<Context*, uint64_t>> connected;
    ASockTcpServer server;
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        std::lock_guard<std::mutex> guard(lock);
        connected.push_back({ctx_ptr, ctx_ptr->connection_id});
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    bool is_context_reused = false;
    // more connections than the number of Contexts in the cache
    const size_t connect_cnt = asock::DEFAULT_MAX_EVENT + 50;
    for (size_t i = 0; i < connect_cnt; i++) {
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        ASSERT_TRUE(WaitFor([&] {
            std::lock_guard<std::mutex> guard(lock);
            return connected.size() == i + 1;
        }));
        const std::pair<Context*, uint64_t> first = connected.front();
        const std::pair<Context*, uint64_t> current = connected.back();
        ASSERT_NE(current.second, 0u);
        if (i > 0) {
            is_context_reused = is_context_reused || current.first == first.first;
            ASSERT_NE(current.second, first.second);
            ASSERT_FALSE(server.SendDataById(first.second, "secret", 6));
        }
        ASSERT_TRUE(server.SendDataById(current.second, "mine", 4));
        const std::string expected = MakePacket("mine");
        ASSERT_TRUE(RecvAll(peer, expected.length()) == expected);
        peer.Close();
        ASSERT_TRUE(WaitFor([&] { return server.GetCountOfClients() == 0; }));
        ASSERT_FALSE(server.SendDataById(current.second, "late", 4));
    }
    EXPECT_TRUE(is_context_reused); // otherwise this test checks nothing
    server.StopServer();
}

// An id stays harmless after the server stopped, and after it runs again.
TEST_F(RegressionTest, SendByIdAfterStopServer) {
    const int port = FreePort();
    std::atomic<uint64_t> last_id{0};
    ASockTcpServer server;
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) { last_id = ctx_ptr->connection_id; });
    EXPECT_FALSE(server.SendDataById(1, "x", 1)); // never run
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return last_id != 0; }));
    const uint64_t old_id = last_id;
    EXPECT_FALSE(server.SendDataById(0, "x", 1));
    EXPECT_FALSE(server.SendDataById(old_id, nullptr, 1));
    EXPECT_TRUE(server.SendDataById(old_id, "x", 1));
    server.StopServer();
    EXPECT_FALSE(server.SendDataById(old_id, "x", 1));

    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket next_peer;
    ASSERT_TRUE(next_peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return last_id != old_id; }));
    EXPECT_FALSE(server.SendDataById(old_id, "secret", 6));
    EXPECT_TRUE(server.SendDataById(last_id, "mine", 4));
    EXPECT_TRUE(RecvAll(next_peer, MakePacket("mine").length()) == MakePacket("mine"));
    server.StopServer();
}

// Within the callback it is the same as SendData : the order is kept with batching too.
TEST_F(RegressionTest, SendByIdWithinCallback) {
    const int port = FreePort();
    ASockTcpServer server;
    server.SetSendBatching(true);
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        return server.SendData(ctx_ptr, "a", 1) &&
               server.SendDataById(ctx_ptr->connection_id, data, len) &&
               server.SendData(ctx_ptr, "z", 1);
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(MakePacket("hello"));
    const std::string expected = MakePacket("a") + MakePacket("hello") + MakePacket("z");
    EXPECT_TRUE(RecvAll(peer, expected.length()) == expected);
    server.StopServer();
}

int CountSendDataWarnings(const std::string& output) {
    int cnt = 0;
    for (size_t pos = output.find("SendData() was called outside"); pos != std::string::npos;
         pos = output.find("SendData() was called outside", pos + 1)) {
        cnt++;
    }
    return cnt;
}

// Every correct usage : no warning
TEST_F(RegressionTest, NoWarningWithinCallbacks) {
    const unsigned short port = FreePort();
    std::atomic<uint64_t> last_id{0};
    std::atomic<bool> is_disconnected{false};
    std::atomic<int> recv_cnt{0};
    testing::internal::CaptureStderr();
    {
        TcpEchoServer echo;
        echo.server.SetCbOnClientConnected([&](Context* ctx_ptr) {
            EXPECT_TRUE(echo.server.SendData(ctx_ptr, "connected", 9));
            last_id = ctx_ptr->connection_id;
        });
        echo.server.SetCbOnClientDisconnected([&](Context* ctx_ptr) {
            EXPECT_FALSE(echo.server.SendData(ctx_ptr, "x", 1));
            is_disconnected = true;
        });
        EXPECT_TRUE(echo.Run(port));
        ASockTcpClient client;
        client.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
            recv_cnt++;
            return true;
        });
        EXPECT_TRUE(client.InitTcpClient(LOCAL_IP, port));
        EXPECT_TRUE(client.SendToServer("echo", 4));
        EXPECT_TRUE(WaitFor([&] { return recv_cnt == 2; }));
        EXPECT_TRUE(echo.server.SendDataById(last_id, "later", 5));
        EXPECT_TRUE(WaitFor([&] { return recv_cnt == 3; }));
        client.Disconnect();
        EXPECT_TRUE(WaitFor([&] { return is_disconnected.load(); }));
        echo.server.StopServer();
    }
    EXPECT_EQ(CountSendDataWarnings(testing::internal::GetCapturedStderr()), 0);
}

// Wrong usage : from another thread, and within the callback of another connection.
// The data is still sent, and it is reported only once per server.
TEST_F(RegressionTest, WarningOutsideOfCallbacks) {
    for (int is_other_callback = 0; is_other_callback < 2; is_other_callback++) {
        const int port = FreePort();
        std::atomic<Context*> first{nullptr};
        ASockTcpServer server;
        server.SetCbOnClientConnected([&](Context* ctx_ptr) {
            Context* expected = nullptr;
            first.compare_exchange_strong(expected, ctx_ptr);
        });
        server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
            return server.SendData(first, "a", 1) && server.SendData(first, "b", 1);
        });
        testing::internal::CaptureStderr();
        EXPECT_TRUE(server.RunTcpServer(LOCAL_IP, port));
        RawSocket peer;
        EXPECT_TRUE(peer.Connect(port));
        EXPECT_TRUE(WaitFor([&] { return first != nullptr; }));
        RawSocket other_peer;
        if (is_other_callback) {
            EXPECT_TRUE(other_peer.Connect(port));
            other_peer.Send(MakePacket("go"));
        } else {
            EXPECT_TRUE(server.SendData(first, "a", 1));
            EXPECT_TRUE(server.SendData(first, "b", 1));
        }
        const std::string expected = MakePacket("a") + MakePacket("b");
        EXPECT_TRUE(RecvAll(peer, expected.length()) == expected);
        server.StopServer();
        EXPECT_EQ(CountSendDataWarnings(testing::internal::GetCapturedStderr()), 1);
    }
}

// Threads send to old and new ids while clients come and go, and the server stops while
// they are still sending. Every client may get data with its own id only.
TEST_F(RegressionTest, SendByIdWhileClientsComeAndGo) {
    const unsigned short port = FreePort();
    std::mutex lock;
    std::vector<uint64_t> ids;
    std::atomic<bool> is_stop{false};
    std::atomic<int> recv_cnt{0};
    std::atomic<int> wrong_cnt{0};
    ASockTcpServer server;
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        // The first packet tells the client its id.
        const std::string id = std::to_string(ctx_ptr->connection_id);
        server.SendData(ctx_ptr, id.data(), id.length());
        std::lock_guard<std::mutex> guard(lock);
        ids.push_back(ctx_ptr->connection_id);
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    std::vector<std::thread> senders;
    for (int t = 0; t < 3; t++) {
        senders.push_back(std::thread([&, t] {
            for (size_t i = t; !is_stop; i++) {
                uint64_t id = 0;
                {
                    std::lock_guard<std::mutex> guard(lock);
                    if (!ids.empty()) { // the last 10 ids : living and closed ones
                        id = ids[ids.size() - 1 - i % (std::min)(ids.size(), size_t(10))];
                    }
                }
                const std::string data = std::to_string(id);
                server.SendDataById(id, data.data(), data.length());
                if (i % 64 == 0) {
                    SleepMs(1);
                }
            }
        }));
    }
    std::vector<std::thread> clients;
    for (int t = 0; t < 3; t++) {
        clients.push_back(std::thread([&] {
            for (int i = 0; i < 60; i++) {
                std::string my_id;
                ASockTcpClient client;
                client.SetCbOnRecvedCompletePacket(
                    [&](Context*, const char* data, size_t len) {
                        const std::string id(data, len);
                        if (my_id.empty()) {
                            my_id = id;
                        } else {
                            recv_cnt++;
                            wrong_cnt += (id != my_id);
                        }
                        return true;
                    });
                if (client.InitTcpClient(LOCAL_IP, port)) {
                    SleepMs(5);
                    client.Disconnect();
                }
            }
        }));
    }
    for (std::thread& client : clients) {
        client.join();
    }
    RawSocket peer; // still connected when the server stops
    EXPECT_TRUE(peer.Connect(port));
    SleepMs(50);
    server.StopServer();
    SleepMs(20);
    is_stop = true;
    for (std::thread& sender : senders) {
        sender.join();
    }
    EXPECT_GT(recv_cnt, 0);
    EXPECT_EQ(wrong_cnt, 0);
}

////////////////////////////////////////////////////////////////////////////////
// The limit of data waiting to be sent
////////////////////////////////////////////////////////////////////////////////
// The peer does not receive. Sends until a packet is refused, returns the bytes that
// were accepted. (empty : nothing was refused)
std::string SendUntilRefused(const std::function<bool(const std::string&)>& send,
                             size_t packet_len, size_t max_cnt = 1000) {
    std::string accepted;
    for (size_t i = 0; i < max_cnt; i++) {
        const std::string data = MakePattern(i, packet_len);
        if (!send(data)) {
            return accepted;
        }
        accepted += MakePacket(data);
    }
    return std::string();
}

TEST_F(RegressionTest, ServerPendingSendLimit) {
    const int port = FreePort();
    const size_t max_size = 4 * 1024 * 1024;
    std::atomic<uint64_t> id{0};
    ASockTcpServer server;
    server.SetMaxPendingSendSize(max_size);
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) { id = ctx_ptr->connection_id; });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return id != 0; }));
    size_t size = 1;
    EXPECT_TRUE(server.GetPendingSendSizeById(id, &size));
    EXPECT_EQ(size, 0u);
    std::string accepted = SendUntilRefused([&](const std::string& data) {
        return server.SendDataById(id, data.data(), data.length());
    }, 100000);
    ASSERT_FALSE(accepted.empty());
    EXPECT_TRUE(server.GetPendingSendSizeById(id, &size));
    EXPECT_LE(size, max_size);
    EXPECT_GT(size, max_size - 300000);
    // The connection is still open, and exactly the accepted packets arrive.
    EXPECT_EQ(server.GetCountOfClients(), 1);
    EXPECT_TRUE(RecvAll(peer, accepted.length()) == accepted);
    EXPECT_TRUE(WaitFor([&] {
        return server.GetPendingSendSizeById(id, &size) && size == 0;
    }));
    EXPECT_TRUE(server.SendDataById(id, "again", 5));
    EXPECT_TRUE(RecvAll(peer, MakePacket("again").length()) == MakePacket("again"));
    peer.Close();
    EXPECT_TRUE(WaitFor([&] { return !server.GetPendingSendSizeById(id, &size); }));
    server.StopServer();
}

TEST_F(RegressionTest, ClientPendingSendLimit) {
    const unsigned short port = FreePort();
    const size_t max_size = 4 * 1024 * 1024;
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    ASockTcpClient client;
    client.SetMaxPendingSendSize(max_size);
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    const std::function<bool(const std::string&)> send = [&](const std::string& data) {
        return client.SendToServer(data.data(), data.length());
    };
    const std::string accepted = SendUntilRefused(send, 100000);
    ASSERT_FALSE(accepted.empty());
    EXPECT_LE(client.GetPendingSendSize(), max_size);
    EXPECT_GT(client.GetPendingSendSize(), max_size - 300000);
    EXPECT_TRUE(client.IsConnected());
    EXPECT_TRUE(RecvAll(peer, accepted.length()) == accepted);
    EXPECT_TRUE(WaitFor([&] { return client.GetPendingSendSize() == 0; }));
    // What is still waiting is dropped with the connection.
    ASSERT_FALSE(SendUntilRefused(send, 100000).empty());
    client.Disconnect();
    EXPECT_EQ(client.GetPendingSendSize(), 0u);
}

// Tiny packets need more memory than their data : this must be limited too.
TEST_F(RegressionTest, PendingSendLimitCountsTinyPackets) {
    const int port = FreePort();
    const size_t max_size = 1024 * 1024;
    std::atomic<uint64_t> id{0};
    ASockTcpServer server;
    server.SetMaxPendingSendSize(max_size);
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) { id = ctx_ptr->connection_id; });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return id != 0; }));
    // fill the socket buffer
    const std::string data(100000, 'a');
    std::string expected;
    for (int i = 0; i < 1000; i++) {
        size_t size = 0;
        ASSERT_TRUE(server.GetPendingSendSizeById(id, &size));
        if (size > 0) {
            break;
        }
        ASSERT_TRUE(server.SendDataById(id, data.data(), data.length()));
        expected += MakePacket(data);
        SleepMs(1);
    }
    const std::string accepted = SendUntilRefused([&](const std::string& tiny) {
        return server.SendDataById(id, tiny.data(), tiny.length());
    }, 1, 1000000);
    ASSERT_FALSE(accepted.empty());
    EXPECT_LE(accepted.length() / MakePacket("a").length(),
              max_size / asock::PENDING_SEND_ITEM_SIZE);
    expected += accepted;
    EXPECT_TRUE(RecvAll(peer, expected.length()) == expected);
    server.StopServer();
}

// A single packet is always accepted if nothing is waiting. 0 means no limit.
TEST_F(RegressionTest, PendingSendLimitSpecialCases) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    const std::string big(20 * 1024 * 1024, 'b');
    ASockTcpClient client;
    client.SetMaxPendingSendSize(1000);
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    // Windows takes the first big packets completely, even if nobody receives.
    std::string expected;
    for (int i = 0; i < 5 && client.GetPendingSendSize() == 0; i++) {
        EXPECT_TRUE(client.SendToServer(big.data(), big.length()));
        expected += MakePacket(big);
    }
    EXPECT_GT(client.GetPendingSendSize(), 1000u);
    EXPECT_FALSE(client.SendToServer("x", 1));
    EXPECT_TRUE(RecvAll(peer, expected.length()) == expected);
    client.Disconnect();

    ASockTcpClient unlimited;
    unlimited.SetMaxPendingSendSize(0);
    ASSERT_TRUE(unlimited.InitTcpClient(LOCAL_IP, port));
    RawSocket next_peer(listener.Accept());
    for (int i = 0; i < 7; i++) { // more than the default limit
        EXPECT_TRUE(unlimited.SendToServer(big.data(), big.length()));
    }
    EXPECT_GT(unlimited.GetPendingSendSize(), asock::DEFAULT_MAX_PENDING_SEND_SIZE);
    unlimited.Disconnect();
}

// With batching, SendData must not return true for a packet that is refused later.
TEST_F(RegressionTest, PendingSendLimitWithBatching) {
    const int port = FreePort();
    const size_t max_size = 1024 * 1024;
    std::string accepted;
    std::atomic<bool> is_done{false};
    std::atomic<size_t> size{0};
    ASockTcpServer server;
    server.SetSendBatching(true);
    server.SetMaxPendingSendSize(max_size);
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
        accepted = SendUntilRefused([&](const std::string& data) {
            return server.SendData(ctx_ptr, data.data(), data.length());
        }, 10000, 10000);
        size = ctx_ptr->pending_send_size.load();
        is_done = true;
        return true;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(MakePacket("go"));
    ASSERT_TRUE(WaitFor([&] { return is_done.load(); }, 20000));
    ASSERT_FALSE(accepted.empty());
    EXPECT_LE(size, max_size);
    EXPECT_EQ(server.GetCountOfClients(), 1);
    EXPECT_TRUE(RecvAll(peer, accepted.length()) == accepted);
    server.StopServer();
}

////////////////////////////////////////////////////////////////////////////////
// DisconnectById()
////////////////////////////////////////////////////////////////////////////////
// A server that remembers the ids of connected and disconnected clients
struct DisconnectServer {
    std::mutex lock;
    std::vector<uint64_t> connected;
    std::vector<uint64_t> disconnected;
    std::atomic<int> recv_cnt{0};
    ASockTcpServer server;

    DisconnectServer() {
        server.SetCbOnRecvedCompletePacket([this](Context*, const char*, size_t) {
            recv_cnt++;
            return true;
        });
        server.SetCbOnClientConnected([this](Context* ctx_ptr) {
            std::lock_guard<std::mutex> guard(lock);
            connected.push_back(ctx_ptr->connection_id);
        });
        server.SetCbOnClientDisconnected([this](Context* ctx_ptr) {
            std::lock_guard<std::mutex> guard(lock);
            disconnected.push_back(ctx_ptr->connection_id);
        });
    }
    // returns the id of the new connection
    uint64_t Connect(RawSocket& peer, int port) {
        const size_t cnt = Count(connected);
        EXPECT_TRUE(peer.Connect(port));
        EXPECT_TRUE(WaitFor([&] { return Count(connected) == cnt + 1; }));
        std::lock_guard<std::mutex> guard(lock);
        return connected.back();
    }
    size_t Count(const std::vector<uint64_t>& ids) {
        std::lock_guard<std::mutex> guard(lock);
        return ids.size();
    }
};

// The peer neither sends nor closes anything. Only the given client is disconnected.
TEST_F(RegressionTest, DisconnectByIdSilentPeer) {
    const int port = FreePort();
    DisconnectServer test;
    EXPECT_FALSE(test.server.DisconnectById(1)); // never run
    ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
    RawSocket other;
    const uint64_t other_id = test.Connect(other, port);
    for (size_t i = 0; i < 5; i++) {
        RawSocket peer;
        const uint64_t id = test.Connect(peer, port);
        EXPECT_TRUE(test.server.DisconnectById(id));
        EXPECT_FALSE(test.server.SendDataById(id, "x", 1));
        ASSERT_TRUE(WaitFor([&] { return test.Count(test.disconnected) == i + 1; }, 1000));
        EXPECT_TRUE(peer.IsClosedByPeer(1000));
        EXPECT_EQ(test.disconnected.back(), id);
        EXPECT_TRUE(WaitFor([&] { return !test.server.DisconnectById(id); }));
    }
    EXPECT_FALSE(test.server.DisconnectById(0));
    EXPECT_EQ(test.server.GetCountOfClients(), 1);
    EXPECT_TRUE(test.server.SendDataById(other_id, "mine", 4));
    EXPECT_TRUE(RecvAll(other, MakePacket("mine").length()) == MakePacket("mine"));
    test.server.StopServer();
    EXPECT_FALSE(test.server.DisconnectById(other_id));
}

// The peer does not receive : the waiting data is dropped with the connection.
TEST_F(RegressionTest, DisconnectByIdPeerDoesNotReceive) {
    const int port = FreePort();
    DisconnectServer test;
    test.server.SetMaxPendingSendSize(4 * 1024 * 1024);
    ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    const uint64_t id = test.Connect(peer, port);
    ASSERT_FALSE(SendUntilRefused([&](const std::string& data) {
        return test.server.SendDataById(id, data.data(), data.length());
    }, 100000).empty());
    EXPECT_TRUE(test.server.DisconnectById(id));
    EXPECT_TRUE(WaitFor([&] { return test.Count(test.disconnected) == 1; }, 1000));
    EXPECT_TRUE(WaitFor([&] { return test.server.GetCountOfClients() == 0; }, 1000));
    size_t size = 0;
    EXPECT_FALSE(test.server.GetPendingSendSizeById(id, &size));
    test.server.StopServer();
}

// Within the receive callback : what was sent before arrives, and the packets that
// arrived together with this one are not given to the user any more.
TEST_F(RegressionTest, DisconnectByIdWithinCallback) {
    for (const bool is_batching : {false, true}) {
        const int port = FreePort();
        DisconnectServer test;
        test.server.SetSendBatching(is_batching);
        test.server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
            test.recv_cnt++;
            EXPECT_TRUE(test.server.SendData(ctx_ptr, "bye", 3));
            EXPECT_TRUE(test.server.DisconnectById(ctx_ptr->connection_id));
            EXPECT_FALSE(test.server.SendData(ctx_ptr, "late", 4));
            return true;
        });
        ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
        RawSocket peer;
        test.Connect(peer, port);
        peer.Send(MakePacket("1") + MakePacket("2") + MakePacket("3"));
        EXPECT_TRUE(RecvAll(peer, 1000) == MakePacket("bye"));
        EXPECT_TRUE(WaitFor([&] { return test.Count(test.disconnected) == 1; }, 1000));
        EXPECT_EQ(test.recv_cnt, 1);
        test.server.StopServer();
    }
}

TEST_F(RegressionTest, DisconnectByIdWithinConnectedCallback) {
    const int port = FreePort();
    DisconnectServer test;
    test.server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        EXPECT_TRUE(test.server.DisconnectById(ctx_ptr->connection_id));
    });
    ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
    for (size_t i = 0; i < 20; i++) {
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        EXPECT_TRUE(peer.IsClosedByPeer(1000));
        EXPECT_TRUE(WaitFor([&] { return test.Count(test.disconnected) == i + 1; }, 1000));
    }
    EXPECT_EQ(test.server.GetCountOfClients(), 0);
    EXPECT_EQ(test.recv_cnt, 0);
    test.server.StopServer();
}

// The peer keeps sending, and several threads disconnect it at the same time.
TEST_F(RegressionTest, DisconnectByIdWhileReceiving) {
    const int port = FreePort();
    DisconnectServer test;
    ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
    std::string packets;
    for (int i = 0; i < 2000; i++) {
        packets += MakePacket("hello");
    }
    const size_t connect_cnt = 30;
    for (size_t i = 0; i < connect_cnt; i++) {
        RawSocket peer;
        const uint64_t id = test.Connect(peer, port);
        test.recv_cnt = 0;
        std::atomic<bool> is_stop{false};
        std::thread sender([&] {
            while (!is_stop) {
                peer.Send(packets);
            }
        });
        EXPECT_TRUE(WaitFor([&] { return test.recv_cnt > 0; }));
        std::vector<std::thread> threads;
        for (int t = 0; t < 3; t++) {
            threads.push_back(std::thread([&] { test.server.DisconnectById(id); }));
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        EXPECT_TRUE(WaitFor([&] { return test.Count(test.disconnected) == i + 1; }, 1000));
        const int recv_cnt = test.recv_cnt;
        SleepMs(5);
        EXPECT_EQ(test.recv_cnt, recv_cnt);
        is_stop = true;
        sender.join();
    }
    EXPECT_TRUE(test.connected == test.disconnected); // each of them exactly once
    test.server.StopServer();
}

TEST_F(RegressionTest, DisconnectByIdIpc) {
    std::atomic<uint64_t> id{0};
    std::atomic<int> disconnected_cnt{0};
    std::atomic<bool> is_client_notified{false};
    ASockIpcServer server;
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) { id = ctx_ptr->connection_id; });
    server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; });
    ASSERT_TRUE(server.RunIpcServer(ipc_path_.c_str()));
    ASockIpcClient client;
    client.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    client.SetCbOnDisconnectedFromServer([&] { is_client_notified = true; });
    ASSERT_TRUE(client.InitIpcClient(ipc_path_.c_str()));
    ASSERT_TRUE(WaitFor([&] { return id != 0; }));
    EXPECT_TRUE(server.DisconnectById(id));
    EXPECT_TRUE(WaitFor([&] { return is_client_notified.load(); }, 1000));
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }, 1000));
    client.Disconnect();
    server.StopServer();
    EXPECT_EQ(disconnected_cnt, 1);
}

////////////////////////////////////////////////////////////////////////////////
// DisconnectAfterSendById
////////////////////////////////////////////////////////////////////////////////
// The peer receives slowly, and sends data that nobody needs. It still gets everything.
TEST_F(RegressionTest, DisconnectAfterSendDeliversEverything) {
    for (const bool is_batching : {false, true}) {
        const int port = FreePort();
        const std::string answer = MakePattern(1, 8 * 1024 * 1024);
        DisconnectServer test;
        test.server.SetSendBatching(is_batching);
        test.server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
            test.recv_cnt++;
            EXPECT_TRUE(test.server.SendData(ctx_ptr, "first", 5));
            EXPECT_TRUE(test.server.SendData(ctx_ptr, answer.data(), answer.length()));
            EXPECT_TRUE(test.server.SendData(ctx_ptr, "last", 4));
            EXPECT_TRUE(test.server.DisconnectAfterSendById(ctx_ptr->connection_id));
            EXPECT_TRUE(test.server.DisconnectAfterSendById(ctx_ptr->connection_id));
            EXPECT_FALSE(test.server.SendData(ctx_ptr, "late", 4));
            return true;
        });
        ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
        RawSocket peer;
        const uint64_t id = test.Connect(peer, port);
        peer.Send(MakePacket("1") + MakePacket("2"));
        EXPECT_TRUE(WaitFor([&] { return test.recv_cnt == 1; }));
        SleepMs(200);
        peer.Send(MakePacket(std::string(20000, 'x')));
        EXPECT_FALSE(test.server.SendDataById(id, "late", 4));
        EXPECT_EQ(test.Count(test.disconnected), 0u); // data is still waiting
        const std::string expected =
            MakePacket("first") + MakePacket(answer) + MakePacket("last");
        EXPECT_TRUE(RecvAll(peer, expected.length() + 1) == expected);
        EXPECT_TRUE(peer.IsClosedByPeer(1000));
        EXPECT_EQ(test.Count(test.disconnected), 0u); // the peer has not closed it yet
        peer.Close();
        EXPECT_TRUE(WaitFor([&] { return test.Count(test.disconnected) == 1; }, 1000));
        EXPECT_FALSE(test.server.DisconnectAfterSendById(id));
        EXPECT_EQ(test.recv_cnt, 1);
        EXPECT_EQ(test.server.GetCountOfClients(), 0);
        test.server.StopServer();
    }
}

// Called by another thread, and nothing is waiting.
TEST_F(RegressionTest, DisconnectAfterSendIdleClient) {
    const int port = FreePort();
    DisconnectServer test;
    EXPECT_FALSE(test.server.DisconnectAfterSendById(1)); // never run
    ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
    RawSocket other;
    const uint64_t other_id = test.Connect(other, port);
    for (size_t i = 0; i < 5; i++) {
        RawSocket peer;
        const uint64_t id = test.Connect(peer, port);
        EXPECT_TRUE(test.server.SendDataById(id, "bye", 3));
        EXPECT_TRUE(test.server.DisconnectAfterSendById(id));
        EXPECT_TRUE(RecvAll(peer, 1000) == MakePacket("bye"));
        peer.Close();
        EXPECT_TRUE(WaitFor([&] { return test.Count(test.disconnected) == i + 1; }, 1000));
    }
    EXPECT_FALSE(test.server.DisconnectAfterSendById(0));
    EXPECT_EQ(test.server.GetCountOfClients(), 1);
    EXPECT_TRUE(test.server.SendDataById(other_id, "mine", 4));
    EXPECT_TRUE(RecvAll(other, MakePacket("mine").length()) == MakePacket("mine"));
    test.server.StopServer();
    EXPECT_FALSE(test.server.DisconnectAfterSendById(other_id));
}

TEST_F(RegressionTest, DisconnectAfterSendWithinConnectedCallback) {
    const int port = FreePort();
    DisconnectServer test;
    test.server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        EXPECT_TRUE(test.server.SendData(ctx_ptr, "full", 4));
        EXPECT_TRUE(test.server.DisconnectAfterSendById(ctx_ptr->connection_id));
    });
    ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
    for (size_t i = 0; i < 20; i++) {
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        EXPECT_TRUE(RecvAll(peer, 1000) == MakePacket("full"));
        peer.Close();
        EXPECT_TRUE(WaitFor([&] { return test.Count(test.disconnected) == i + 1; }, 1000));
    }
    EXPECT_EQ(test.server.GetCountOfClients(), 0);
    test.server.StopServer();
}

// The peer got everything, but it never closes the connection.
TEST_F(RegressionTest, DisconnectAfterSendTimeLimit) {
    struct Server : public ASockTcpServer {
        Server() { close_timeout_secs_ = 1; }
    };
    const int port = FreePort();
    std::atomic<uint64_t> id{0};
    std::atomic<int> disconnected_cnt{0};
    Server server;
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) { id = ctx_ptr->connection_id; });
    server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return id != 0; }));
    EXPECT_TRUE(server.DisconnectAfterSendById(id));
    EXPECT_TRUE(peer.IsClosedByPeer(500));
    EXPECT_EQ(disconnected_cnt, 0);
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }, 3000));
    EXPECT_EQ(server.GetCountOfClients(), 0);

    // DisconnectById() does not wait.
    id = 0;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return id != 0; }));
    EXPECT_TRUE(server.DisconnectAfterSendById(id));
    EXPECT_TRUE(server.DisconnectById(id));
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 2; }, 500));

    // StopServer() does not wait either.
    id = 0;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return id != 0; }));
    EXPECT_TRUE(server.DisconnectAfterSendById(id));
    EXPECT_LT(ElapsedMs([&] { server.StopServer(); }), 900);
    EXPECT_EQ(disconnected_cnt, 2);
}

// Peers disappear, and several threads disconnect them at the same time.
TEST_F(RegressionTest, DisconnectAfterSendManyClients) {
    const int port = FreePort();
    const std::string answer = MakePattern(2, 300000);
    DisconnectServer test;
    ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
    const size_t round_cnt = 100;
    for (size_t i = 0; i < round_cnt; i++) {
        RawSocket peer;
        const uint64_t id = test.Connect(peer, port);
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; t++) {
            threads.push_back(std::thread([&, t] {
                test.server.SendDataById(id, answer.data(), answer.length());
                if (t == 3 && i % 3 == 0) {
                    test.server.DisconnectById(id);
                } else {
                    test.server.DisconnectAfterSendById(id);
                }
            }));
        }
        if (i % 2 == 0) {
            peer.CloseHard();
        } else {
            RecvAll(peer, answer.length() * 5);
            peer.Close();
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        EXPECT_TRUE(WaitFor([&] { return test.Count(test.disconnected) == i + 1; }, 3000));
    }
    EXPECT_TRUE(test.connected == test.disconnected); // each of them exactly once
    test.server.StopServer();
}

////////////////////////////////////////////////////////////////////////////////
// SetRawMode
////////////////////////////////////////////////////////////////////////////////
// A protocol without a header : every message ends with a newline. The answer is the message.
// Every connection has its own state in Context::user_data.
class RawLineServer : public ASockTcpServer {
  public:
    struct State {
        explicit State(std::atomic<int>* cnt) : alive_cnt(cnt) { (*alive_cnt)++; }
        ~State() { (*alive_cnt)--; }
        std::atomic<int>* alive_cnt;
        size_t line_cnt {0};
        size_t unused_len {0}; // what was left at the end of the last call
    };
    ~RawLineServer() { StopServer(); }
    std::atomic<int> state_cnt{0};
    std::atomic<int> framed_cnt{0}; // must not be invoked
    std::atomic<int> connected_cnt{0};
    std::atomic<int> disconnected_cnt{0};
    std::atomic<int> error_cnt{0};
    std::atomic<size_t> line_cnt_at_end{0};

  private:
    void OnClientConnected(Context* ctx_ptr) override {
        if (ctx_ptr->user_data != nullptr) { // left by a former client
            error_cnt++;
        }
        ctx_ptr->user_data = std::make_shared<State>(&state_cnt);
        connected_cnt++;
    }
    void OnClientDisconnected(Context* ctx_ptr) override {
        line_cnt_at_end = static_cast<State*>(ctx_ptr->user_data.get())->line_cnt;
        disconnected_cnt++;
    }
    bool OnRecvedCompleteData(Context*, const char* const, size_t) override {
        framed_cnt++;
        return true;
    }
    size_t OnRecvedRawData(Context* ctx_ptr, const char* const data, size_t len) override {
        State* state = static_cast<State*>(ctx_ptr->user_data.get());
        if (len == 0 || len <= state->unused_len) { // 0 was returned : there must be more now
            error_cnt++;
        }
        const char* end = static_cast<const char*>(memchr(data, '\n', len));
        if (end == nullptr) {
            state->unused_len = len;
            return 0;
        }
        const size_t line_len = end - data + 1;
        state->unused_len = 0;
        state->line_cnt++;
        SendData(ctx_ptr, data, line_len);
        return line_len;
    }
};

TEST_F(RegressionTest, RawModeMessages) {
    for (const bool is_batching : {false, true}) {
        for (const size_t buffer_len : {1u, 16u, 100000u}) {
            const int port = FreePort();
            RawLineServer server;
            server.SetRawMode(true);
            server.SetSendBatching(is_batching);
            ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, buffer_len));
            RawSocket peer;
            ASSERT_TRUE(peer.Connect(port));

            // Byte by byte. The bytes that look like a header have no meaning.
            const std::string slow("\0\0\0\1abc\n\xFF\xFF\xFF\xFF\n", 13);
            for (const char ch : slow) {
                peer.Send(std::string(1, ch));
                SleepMs(2);
            }
            EXPECT_TRUE(RecvAll(peer, slow.length()) == slow);

            // Many messages at once, the last one is not complete.
            std::string lines;
            for (size_t i = 0; i < 2000; i++) {
                lines += MakePattern(i, i % 700) + "\n";
            }
            peer.Send(lines + "rest");
            EXPECT_TRUE(RecvAll(peer, lines.length()) == lines);
            char ch = 0;
            EXPECT_LT(peer.Recv(&ch, 1, 50), 0); // nothing more
            peer.Send(" of it\n");
            EXPECT_TRUE(RecvAll(peer, 11) == "rest of it\n");
            peer.Close();
            EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 1; }));
            EXPECT_EQ(server.line_cnt_at_end, 2003u);
            EXPECT_EQ(server.framed_cnt, 0);
            EXPECT_EQ(server.error_cnt, 0);
        }
    }
}

// The buffer grows for a long message, but not more than SetMaxPacketLen() allows.
TEST_F(RegressionTest, RawModeMaxPacketLen) {
    const int port = FreePort();
    RawLineServer server;
    server.SetRawMode(true);
    ASSERT_TRUE(server.SetMaxPacketLen(1000));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, 16));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    const std::string longest = MakePattern(0, 999) + "\n";
    for (int i = 0; i < 3; i++) {
        peer.Send(longest);
        EXPECT_TRUE(RecvAll(peer, longest.length()) == longest);
    }
    peer.Send(MakePattern(0, 1000) + "\n");
    EXPECT_TRUE(peer.IsClosedByPeer(1000));
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 1; }));
    EXPECT_TRUE(server.IsServerRunning());

    // The buffer is larger than the limit, the message arrives at once.
    server.StopServer();
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, 100000));
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(longest);
    EXPECT_TRUE(RecvAll(peer, longest.length()) == longest);
    peer.Send(MakePattern(0, 1000));
    EXPECT_TRUE(peer.IsClosedByPeer(1000));
    EXPECT_EQ(server.error_cnt, 0);

    // SendData() has the same limit.
    ASockTcpClient client;
    client.SetRawMode(true);
    ASSERT_TRUE(client.SetMaxPacketLen(10));
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, static_cast<unsigned short>(port)));
    EXPECT_TRUE(client.SendToServer("0123456789", 10));
    EXPECT_FALSE(client.SendToServer("0123456789a", 11));
    client.Disconnect();
}

TEST_F(RegressionTest, RawModeInvalidResult) {
    const int port = FreePort();
    ASockTcpServer server;
    std::atomic<int> recv_cnt{0};
    EXPECT_FALSE(server.SetCbOnRecvedRawData(nullptr));
    server.SetRawMode(true);
    EXPECT_TRUE(server.SetCbOnRecvedRawData([&](Context*, const char*, size_t len) {
        recv_cnt++;
        return len + 1;
    }));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send("hello");
    EXPECT_TRUE(peer.IsClosedByPeer(1000));
    EXPECT_NE(server.GetLastErrMsg().find("raw mode error"), std::string::npos);
    EXPECT_EQ(recv_cnt, 1);
    EXPECT_TRUE(server.IsServerRunning());
    server.StopServer();
}

// Much data in both directions, and the callback uses arbitrary parts of it.
TEST_F(RegressionTest, RawModeLargeStream) {
    const int port = FreePort();
    const std::string stream = MakePattern(3, 20 * 1024 * 1024);
    ASockTcpServer server;
    server.SetRawMode(true);
    server.SetMaxPendingSendSize(0);
    server.SetCbOnRecvedRawData([&](Context* ctx_ptr, const char* data, size_t len) {
        const size_t used_len = len > 10 ? len / 3 : len;
        EXPECT_TRUE(server.SendData(ctx_ptr, data, used_len));
        return used_len;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, 50000));

    std::string received;
    std::atomic<size_t> received_len{0};
    ASockTcpClient client;
    client.SetRawMode(true);
    client.SetMaxPendingSendSize(0);
    client.SetCbOnRecvedRawData([&](Context*, const char* data, size_t len) {
        const size_t used_len = len % 5 == 4 && len < 30000 ? 0 : len; // sometimes wait for more
        received.append(data, used_len);
        received_len = received.length() + (len - used_len);
        return used_len;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, static_cast<unsigned short>(port)));
    for (size_t sent_len = 0, i = 0; sent_len < stream.length(); i++) {
        const size_t len = (std::min)(i * 7919 % 100000, stream.length() - sent_len);
        ASSERT_TRUE(client.SendToServer(stream.data() + sent_len, len)); // also 0 bytes
        sent_len += len;
    }
    EXPECT_TRUE(WaitFor([&] { return received_len == stream.length(); }, 20000));
    client.Disconnect();
    server.StopServer();
    EXPECT_GE(received.length() + 30000, stream.length());
    EXPECT_TRUE(stream.compare(0, received.length(), received) == 0);
}

// The client talks to a program that does not use asock.
TEST_F(RegressionTest, RawModeClient) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    std::mutex lock;
    std::string received;
    std::atomic<int> state_cnt{0};
    ASockTcpClient client;
    client.SetRawMode(true);
    client.SetCbOnRecvedRawData([&](Context* ctx_ptr, const char* data, size_t len) -> size_t {
        if (ctx_ptr->user_data == nullptr) {
            ctx_ptr->user_data = std::make_shared<RawLineServer::State>(&state_cnt);
        }
        if (len < 5) {
            return 0;
        }
        std::lock_guard<std::mutex> guard(lock);
        received.append(data, 5);
        return 5;
    });
    for (int i = 0; i < 3; i++) { // the same client connects again
        ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
        EXPECT_EQ(state_cnt, 0);
        RawSocket peer(listener.Accept());
        EXPECT_TRUE(client.SendToServer("GET / HTTP/1.1\r\n", 16));
        EXPECT_TRUE(client.SendToServer("", 0));
        EXPECT_TRUE(client.SendToServer("\r\n", 2));
        EXPECT_TRUE(RecvAll(peer, 18) == "GET / HTTP/1.1\r\n\r\n");
        peer.Send("ab");
        EXPECT_TRUE(WaitFor([&] { return state_cnt == 1; }));
        peer.Send("cde12"); // the rest is dropped with the connection
        EXPECT_TRUE(WaitFor([&] {
            std::lock_guard<std::mutex> guard(lock);
            return received == "abcde";
        }));
        {//lock scope
            std::lock_guard<std::mutex> guard(lock);
            received.clear();
        }
        if (i == 1) {
            peer.Close();
            EXPECT_TRUE(WaitFor([&] { return !client.IsConnected(); }));
        }
        client.Disconnect();
        EXPECT_EQ(state_cnt, 0);
    }
}

// The default does not change : both sides have the header.
TEST_F(RegressionTest, RawModeIsOptional) {
    const int port = FreePort();
    RawLineServer server;
    server.SetRawMode(true);
    server.SetRawMode(false);
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(MakePacket("a\n"));
    EXPECT_TRUE(WaitFor([&] { return server.framed_cnt == 1; }));
    peer.Send("GET / HTTP/1.1\r\n\r\n"); // "GET " is a length that is too large
    EXPECT_TRUE(peer.IsClosedByPeer(1000));
    EXPECT_EQ(server.framed_cnt, 1);
}

TEST_F(RegressionTest, RawModeIpc) {
    ASockIpcServer server;
    server.SetRawMode(true);
    server.SetCbOnRecvedRawData([&](Context* ctx_ptr, const char* data, size_t len) {
        server.SendData(ctx_ptr, data, len);
        return len;
    });
    ASSERT_TRUE(server.RunIpcServer(ipc_path_.c_str()));
    std::string received;
    std::atomic<size_t> received_len{0};
    ASockIpcClient client;
    client.SetRawMode(true);
    client.SetCbOnRecvedRawData([&](Context*, const char* data, size_t len) {
        received.append(data, len);
        received_len = received.length();
        return len;
    });
    ASSERT_TRUE(client.InitIpcClient(ipc_path_.c_str()));
    std::string sent;
    for (size_t i = 0; i < 500; i++) {
        const std::string data = MakePattern(i, i * 13 % 3000);
        ASSERT_TRUE(client.SendToServer(data.data(), data.length()));
        sent += data;
    }
    EXPECT_TRUE(WaitFor([&] { return received_len == sent.length(); }));
    client.Disconnect();
    server.StopServer();
    EXPECT_TRUE(received == sent);
}

TEST_F(RegressionTest, RawModeRefusesFilesAndUdp) {
    const int port = FreePort();
    RawLineServer server;
    server.SetRawMode(true);
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    ASockTcpClient client;
    client.SetRawMode(true);
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, static_cast<unsigned short>(port)));
    EXPECT_FALSE(client.SendFileToServer("any"));
    EXPECT_NE(client.GetLastErrMsg().find("raw mode"), std::string::npos);
    EXPECT_FALSE(server.SendFileById(1, "any"));
    EXPECT_NE(server.GetLastErrMsg().find("raw mode"), std::string::npos);
    client.Disconnect();

    ASockUdpServer udp_server;
    udp_server.SetRawMode(true);
    EXPECT_FALSE(udp_server.RunUdpServer(LOCAL_IP, FreePort(SOCK_DGRAM), 1000));
    EXPECT_NE(udp_server.GetLastErrMsg().find("raw mode"), std::string::npos);
    EXPECT_FALSE(udp_server.IsServerRunning());
    ASockUdpClient udp_client;
    udp_client.SetRawMode(true);
    EXPECT_FALSE(udp_client.InitUdpClient(LOCAL_IP, FreePort(SOCK_DGRAM), 1000));
    EXPECT_NE(udp_client.GetLastErrMsg().find("raw mode"), std::string::npos);
    EXPECT_FALSE(udp_client.IsConnected());
}

// The Context of a closed connection is used again : the next client must not find the state
// or the unused data of the former one.
TEST_F(RegressionTest, RawModeUserData) {
    const int port = FreePort();
    RawLineServer server;
    server.SetRawMode(true);
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, 1000, 1));
    for (int i = 0; i < 50; i++) {
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send("hello\nunused");
        EXPECT_TRUE(RecvAll(peer, 6) == "hello\n");
        EXPECT_EQ(server.state_cnt, 1);
        if (i % 2 == 0) {
            peer.CloseHard();
        } else {
            peer.Close();
        }
        EXPECT_TRUE(WaitFor([&] { return server.state_cnt == 0; }));
        EXPECT_EQ(server.disconnected_cnt, i + 1);
        EXPECT_EQ(server.line_cnt_at_end, 1u);
    }
    EXPECT_EQ(server.error_cnt, 0);

    // Without the disconnected callback.
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    EXPECT_TRUE(WaitFor([&] { return server.state_cnt == 1; }));
    server.StopServer();
    EXPECT_EQ(server.state_cnt, 0);
}

// The messages that arrived together with the last one are not given to the user any more.
TEST_F(RegressionTest, RawModeDisconnectWithinCallback) {
    for (const bool is_after_send : {false, true}) {
        const int port = FreePort();
        std::atomic<int> recv_cnt{0};
        std::atomic<int> disconnected_cnt{0};
        ASockTcpServer server;
        server.SetRawMode(true);
        server.SetCbOnRecvedRawData([&](Context* ctx_ptr, const char*, size_t) -> size_t {
            recv_cnt++;
            EXPECT_TRUE(server.SendData(ctx_ptr, "bye", 3));
            EXPECT_TRUE(is_after_send ? server.DisconnectAfterSendById(ctx_ptr->connection_id) :
                                        server.DisconnectById(ctx_ptr->connection_id));
            return 1;
        });
        server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; });
        ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send("12345");
        EXPECT_TRUE(RecvAll(peer, 1000) == "bye");
        peer.Close();
        EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }, 1000));
        EXPECT_EQ(recv_cnt, 1);
        server.StopServer();
    }

    // The client disconnects itself.
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    std::atomic<int> recv_cnt{0};
    ASockTcpClient client;
    client.SetRawMode(true);
    client.SetCbOnRecvedRawData([&](Context*, const char*, size_t) -> size_t {
        recv_cnt++;
        client.Disconnect();
        return 1;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    peer.Send("12345");
    EXPECT_TRUE(peer.IsClosedByPeer(1000));
    client.Disconnect();
    EXPECT_EQ(recv_cnt, 1);
}

// SendData() refuses data if too much is waiting, and OnSendReady() reports that it can go on.
TEST_F(RegressionTest, RawModePendingSendLimit) {
    const int port = FreePort();
    const std::string stream = MakePattern(4, 30 * 1024 * 1024);
    size_t sent_len = 0; // the callbacks of one connection never run at the same time
    std::atomic<int> refused_cnt{0};
    ASockTcpServer server;
    server.SetRawMode(true);
    server.SetMaxPendingSendSize(1024 * 1024);
    const auto send_more = [&](Context* ctx_ptr) {
        while (sent_len < stream.length()) {
            const size_t len = std::min<size_t>(100000, stream.length() - sent_len);
            if (!server.SendData(ctx_ptr, stream.data() + sent_len, len)) {
                refused_cnt++;
                return;
            }
            sent_len += len;
        }
        server.DisconnectAfterSendById(ctx_ptr->connection_id);
    };
    server.SetCbOnSendReady(send_more);
    server.SetCbOnRecvedRawData([&](Context* ctx_ptr, const char*, size_t len) {
        send_more(ctx_ptr);
        return len;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send("go");
    SleepMs(200);
    EXPECT_TRUE(RecvAll(peer, stream.length() + 1) == stream);
    EXPECT_GT(refused_cnt, 0);
    peer.Close();
    server.StopServer();
}

////////////////////////////////////////////////////////////////////////////////
// SetPacketDelimiter, SetPacketLengthField
////////////////////////////////////////////////////////////////////////////////
// Keeps every packet, and sends it back. The delimiter was removed, so it is added again.
class PacketServer : public ASockTcpServer {
  public:
    ~PacketServer() { StopServer(); }
    std::string delimiter;
    std::atomic<int> raw_cnt{0}; // must not be invoked
    std::atomic<int> disconnected_cnt{0};

    std::vector<std::string> TakePackets() {
        std::lock_guard<std::mutex> guard(lock_);
        std::vector<std::string> packets;
        packets.swap(packets_);
        return packets;
    }

  private:
    std::mutex lock_;
    std::vector<std::string> packets_;

    void OnClientDisconnected(Context*) override { disconnected_cnt++; }
    bool OnRecvedCompleteData(Context* ctx_ptr, const char* const data, size_t len) override {
        const std::string packet(data, len);
        {//lock scope
            std::lock_guard<std::mutex> guard(lock_);
            packets_.push_back(packet);
        }
        const std::string answer = packet + delimiter;
        return SendData(ctx_ptr, answer.data(), answer.length());
    }
    size_t OnRecvedRawData(Context*, const char* const, size_t len) override {
        raw_cnt++;
        return len;
    }
};

asock::PacketLengthField MakeLengthField(size_t offset, size_t size,
                                         size_t uncounted_len = asock::ALL_UP_TO_LENGTH_FIELD,
                                         bool is_little_endian = false) {
    asock::PacketLengthField field;
    field.offset = offset;
    field.size = size;
    field.uncounted_len = uncounted_len;
    field.is_little_endian = is_little_endian;
    return field;
}

// The search goes on where it has stopped. Compare it with a simple search. There are only two
// different characters, so parts of the delimiter are everywhere.
TEST_F(RegressionTest, PacketDelimiterSearch) {
    uint32_t seed = 1;
    const auto random = [&](size_t cnt) {
        seed = seed * 1103515245u + 12345u;
        return static_cast<size_t>(seed >> 16) % cnt;
    };
    for (int i = 0; i < 20000; i++) {
        asock::PacketFormat format;
        for (size_t len = 1 + random(4); len > 0; len--) {
            format.delimiter += random(2) == 0 ? 'a' : 'b';
        }
        std::string stream;
        for (size_t len = random(40); len > 0; len--) {
            stream += random(2) == 0 ? 'a' : 'b';
        }
        size_t begin = 0; // of the packet
        size_t end = 0; // of the data that has arrived
        size_t searched_len = 0;
        while (true) {
            const std::string data = stream.substr(begin, end - begin);
            const size_t pos = data.find(format.delimiter);
            const size_t expected_len =
                pos == std::string::npos ? 0 : pos + format.delimiter.length();
            size_t packet_len = 12345;
            ASSERT_TRUE(format.GetPacketLen(data.data(), data.length(), 1000, &searched_len,
                                            &packet_len));
            ASSERT_EQ(packet_len, expected_len) << stream << " " << format.delimiter;
            if (packet_len > 0) {
                ASSERT_EQ(searched_len, 0u);
                begin += packet_len;
            } else if (end == stream.length()) {
                break;
            } else {
                end = (std::min)(end + 1 + random(3), stream.length());
            }
        }
    }
}

TEST_F(RegressionTest, PacketDelimiter) {
    for (const std::string& delimiter : {std::string("\r\n"), std::string(1, '\0')}) {
        for (const size_t buffer_len : {1u, 16u, 100000u}) {
            const int port = FreePort();
            PacketServer server;
            server.delimiter = delimiter;
            ASSERT_TRUE(server.SetPacketDelimiter(delimiter));
            server.SetSendBatching(buffer_len == 16);
            ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, buffer_len));
            RawSocket peer;
            ASSERT_TRUE(peer.Connect(port));

            // Byte by byte, with empty packets, and with parts of the delimiter in the data.
            std::vector<std::string> packets = {"abc", "", "", "a\rb\nc\n\r", "\r", "\n", "end"};
            std::string stream;
            for (const std::string& packet : packets) {
                stream += packet + delimiter;
            }
            for (const char ch : stream) {
                peer.Send(std::string(1, ch));
                SleepMs(2);
            }
            EXPECT_TRUE(RecvAll(peer, stream.length()) == stream);
            EXPECT_TRUE(server.TakePackets() == packets);

            // Many packets at once, the last one is not complete.
            packets.clear();
            stream.clear();
            for (size_t i = 0; i < 2000; i++) {
                packets.push_back(MakePattern(i, i % 700));
                stream += packets.back() + delimiter;
            }
            peer.Send(stream + "rest");
            EXPECT_TRUE(RecvAll(peer, stream.length()) == stream);
            char ch = 0;
            EXPECT_LT(peer.Recv(&ch, 1, 50), 0); // nothing more
            EXPECT_TRUE(server.TakePackets() == packets);
            peer.Send(" of it" + delimiter);
            EXPECT_TRUE(RecvAll(peer, 10 + delimiter.length()) == "rest of it" + delimiter);
            peer.Close();
            EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 1; }));
            EXPECT_EQ(server.raw_cnt, 0);
        }
    }
}

TEST_F(RegressionTest, PacketLengthField) {
    struct Format {
        asock::PacketLengthField field;
        size_t header_len;
        size_t uncounted_len; // the same as in field, or the default of it
        // len : the length of the data behind the header
        std::string MakePacket(size_t index, size_t len) const {
            std::string packet(header_len, '\xEE');
            size_t value = header_len + len - uncounted_len;
            for (size_t i = 0; i < field.size; i++) {
                packet[field.is_little_endian ? field.offset + i :
                                                field.offset + field.size - 1 - i] =
                    static_cast<char>(value & 0xFF);
                value >>= 8;
            }
            return packet + MakePattern(index, len);
        }
    };
    const Format formats[] = {
        {asock::PacketLengthField(),     4,  4}, // kafka
        {MakeLengthField(0, 2),          2,  2}, // dns
        {MakeLengthField(3, 2),          5,  5}, // tls
        {MakeLengthField(4, 2),          7,  6}, // modbus
        {MakeLengthField(16, 2, 0),      19, 0}, // bgp
        {MakeLengthField(0, 4, 0, true), 16, 0}, // mongodb
        {MakeLengthField(0, 3, 4, true), 4,  4}, // mysql
        {MakeLengthField(1, 4, 1),       5,  1}, // postgresql
        {MakeLengthField(0, 3, 9),       9,  9}, // http/2
        {MakeLengthField(3, 4, 8),       8,  8}, // amqp 0-9-1
        {MakeLengthField(1, 1),          2,  2},
    };
    for (const Format& format : formats) {
        for (const size_t buffer_len : {1u, 100000u}) {
            const int port = FreePort();
            PacketServer server;
            ASSERT_TRUE(server.SetPacketLengthField(format.field));
            ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, buffer_len));
            RawSocket peer;
            ASSERT_TRUE(peer.Connect(port));

            std::vector<std::string> packets;
            std::string stream;
            for (const size_t len : {5u, 0u}) {
                packets.push_back(format.MakePacket(len, len));
                stream += packets.back();
            }
            for (const char ch : stream) {
                peer.Send(std::string(1, ch));
                if (buffer_len == 1) {
                    SleepMs(1);
                }
            }
            EXPECT_TRUE(RecvAll(peer, stream.length()) == stream);
            EXPECT_TRUE(server.TakePackets() == packets);

            packets.clear();
            stream.clear();
            const size_t max_len = format.field.size == 1 ? 256 : 60000;
            for (size_t i = 0; i < 1000; i++) {
                packets.push_back(format.MakePacket(i, i * i % (i % 100 == 0 ? max_len : 256)));
                stream += packets.back();
            }
            peer.Send(stream);
            EXPECT_TRUE(RecvAll(peer, stream.length()) == stream);
            EXPECT_TRUE(server.TakePackets() == packets);
            EXPECT_EQ(server.raw_cnt, 0);
            EXPECT_EQ(server.disconnected_cnt, 0);
        }
    }
}

// SetMaxPacketLen() is the limit of the whole packet, no matter how it arrives.
TEST_F(RegressionTest, PacketFormatMaxPacketLen) {
    for (const size_t buffer_len : {16u, 100000u}) {
        const int port = FreePort();
        PacketServer server;
        server.delimiter = "\n";
        ASSERT_TRUE(server.SetPacketDelimiter("\n"));
        ASSERT_TRUE(server.SetMaxPacketLen(1000));
        ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, buffer_len));
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        const std::string longest = MakePattern(0, 999) + "\n";
        for (int i = 0; i < 3; i++) {
            peer.Send(longest);
            EXPECT_TRUE(RecvAll(peer, longest.length()) == longest);
        }
        peer.Send(MakePattern(0, 1000) + "\n");
        EXPECT_TRUE(peer.IsClosedByPeer(1000));
        EXPECT_NE(server.GetLastErrMsg().find("raw mode error"), std::string::npos);
        EXPECT_EQ(server.TakePackets().size(), 3u);
        server.StopServer();

        // Without waiting for the packet.
        server.delimiter.clear();
        ASSERT_TRUE(server.SetPacketLengthField(MakeLengthField(0, 2)));
        ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, buffer_len));
        ASSERT_TRUE(peer.Connect(port));
        const std::string packet = "\x03\xE6" + MakePattern(0, 998);
        peer.Send(packet);
        EXPECT_TRUE(RecvAll(peer, packet.length()) == packet);
        peer.Send("\x03\xE7");
        EXPECT_TRUE(peer.IsClosedByPeer(1000));
        EXPECT_EQ(server.TakePackets().size(), 1u);
        EXPECT_TRUE(server.IsServerRunning());
    }
}

// The length comes from the network.
TEST_F(RegressionTest, PacketLengthFieldInvalid) {
    const int port = FreePort();
    PacketServer server;
    ASSERT_TRUE(server.SetPacketLengthField(MakeLengthField(0, 4, 0)));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    const std::string smallest("\0\0\0\4", 4);
    for (const std::string& header : {std::string("\0\0\0\0", 4), std::string("\0\0\0\3", 4),
                                      std::string("\xFF\xFF\xFF\xFF", 4)}) {
        ASSERT_TRUE(peer.Connect(port));
        peer.Send(smallest + header + "more data");
        EXPECT_TRUE(RecvAll(peer, 100) == smallest);
        peer.Close();
        EXPECT_EQ(server.TakePackets().size(), 1u);
    }
    server.StopServer();

    // The sum does not overflow.
    ASSERT_TRUE(server.SetPacketLengthField(asock::PacketLengthField()));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    ASSERT_TRUE(peer.Connect(port));
    peer.Send("\xFF\xFF\xFF\xFF");
    EXPECT_TRUE(peer.IsClosedByPeer(1000));
    EXPECT_EQ(server.TakePackets().size(), 0u);
}

TEST_F(RegressionTest, PacketFormatSettings) {
    const int port = FreePort();
    PacketServer server;
    EXPECT_FALSE(server.SetPacketDelimiter(""));
    EXPECT_FALSE(server.GetLastErrMsg().empty());
    const size_t too_large = asock::MAX_PROTOCOL_DATA_LEN + 1;
    EXPECT_FALSE(server.SetPacketLengthField(MakeLengthField(0, 0)));
    EXPECT_FALSE(server.SetPacketLengthField(MakeLengthField(0, 5)));
    EXPECT_FALSE(server.SetPacketLengthField(MakeLengthField(too_large, 4, 0)));
    EXPECT_FALSE(server.SetPacketLengthField(MakeLengthField(static_cast<size_t>(-1), 4)));
    EXPECT_FALSE(server.SetPacketLengthField(MakeLengthField(0, 4, too_large)));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    EXPECT_TRUE(IsServing(port)); // with the header of asock : nothing was changed
    server.StopServer();

    // The last one is used.
    ASSERT_TRUE(server.SetPacketDelimiter("\n"));
    ASSERT_TRUE(server.SetPacketLengthField(MakeLengthField(0, 1)));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send("\3a\nb");
    EXPECT_TRUE(RecvAll(peer, 4) == "\3a\nb");
    server.StopServer();
    server.delimiter = "\n";
    ASSERT_TRUE(server.SetPacketDelimiter("\n"));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    ASSERT_TRUE(peer.Connect(port));
    peer.Send("\3a\n");
    EXPECT_TRUE(RecvAll(peer, 3) == "\3a\n");
    EXPECT_FALSE(server.SendFileById(1, "any"));
    EXPECT_NE(server.GetLastErrMsg().find("raw mode"), std::string::npos);
    server.StopServer();
    server.delimiter.clear();
    server.SetRawMode(false);
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    EXPECT_TRUE(IsServing(port));

    ASockUdpServer udp_server;
    ASSERT_TRUE(udp_server.SetPacketDelimiter("\n"));
    EXPECT_FALSE(udp_server.RunUdpServer(LOCAL_IP, FreePort(SOCK_DGRAM), 1000));
    EXPECT_NE(udp_server.GetLastErrMsg().find("raw mode"), std::string::npos);
    ASockUdpClient udp_client;
    ASSERT_TRUE(udp_client.SetPacketLengthField(MakeLengthField(0, 2)));
    EXPECT_FALSE(udp_client.InitUdpClient(LOCAL_IP, FreePort(SOCK_DGRAM), 1000));
    EXPECT_NE(udp_client.GetLastErrMsg().find("raw mode"), std::string::npos);
}

// A connection ends within a packet. The next one, which uses the same Context, must be
// searched from the beginning.
TEST_F(RegressionTest, PacketDelimiterReconnect) {
    const unsigned short port = FreePort();
    PacketServer server;
    server.delimiter = "\n";
    ASSERT_TRUE(server.SetPacketDelimiter("\n"));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, 1000, 1));
    for (int i = 0; i < 20; i++) {
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send("a\nb\n" + MakePattern(i, 100));
        EXPECT_TRUE(RecvAll(peer, 4) == "a\nb\n");
        SleepMs(5); // the rest was searched
        peer.Close();
        EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == i + 1; }));
    }
    server.StopServer();

    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    std::mutex lock;
    std::string received;
    std::atomic<int> disconnected_cnt{0};
    ASockTcpClient client;
    ASSERT_TRUE(client.SetPacketDelimiter("\n"));
    client.SetCbOnRecvedCompletePacket([&](Context*, const char* data, size_t len) {
        std::lock_guard<std::mutex> guard(lock);
        received.append(data, len);
        return true;
    });
    client.SetCbOnDisconnectedFromServer([&] { disconnected_cnt++; });
    for (int i = 0; i < 5; i++) {
        ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
        RawSocket peer(listener.Accept());
        EXPECT_TRUE(client.SendToServer("request\n", 8));
        EXPECT_TRUE(RecvAll(peer, 8) == "request\n");
        peer.Send("a\nb\n" + MakePattern(i, 100));
        EXPECT_TRUE(WaitFor([&] {
            std::lock_guard<std::mutex> guard(lock);
            return received == "ab";
        }));
        SleepMs(5);
        peer.Close();
        EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == i + 1; }));
        std::lock_guard<std::mutex> guard(lock);
        received.clear();
    }
    client.Disconnect();
}

// The packets that arrived together with the last one are not given to the user any more.
TEST_F(RegressionTest, PacketDelimiterDisconnectWithinCallback) {
    for (const bool is_after_send : {false, true}) {
        const int port = FreePort();
        std::atomic<int> recv_cnt{0};
        std::atomic<int> disconnected_cnt{0};
        ASockTcpServer server;
        ASSERT_TRUE(server.SetPacketDelimiter("\n"));
        server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
            recv_cnt++;
            EXPECT_TRUE(server.SendData(ctx_ptr, "bye", 3));
            EXPECT_TRUE(is_after_send ? server.DisconnectAfterSendById(ctx_ptr->connection_id) :
                                        server.DisconnectById(ctx_ptr->connection_id));
            return true;
        });
        server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; });
        ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send("1\n2\n3\n4");
        EXPECT_TRUE(RecvAll(peer, 1000) == "bye");
        peer.Close();
        EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }, 1000));
        EXPECT_EQ(recv_cnt, 1);
        server.StopServer();
    }
}

// Both sides use asock. One packet is much larger than the buffers.
TEST_F(RegressionTest, PacketDelimiterIpc) {
    ASockIpcServer server;
    ASSERT_TRUE(server.SetPacketDelimiter("--"));
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        const std::string answer = std::string(data, len) + "--";
        return server.SendData(ctx_ptr, answer.data(), answer.length());
    });
    ASSERT_TRUE(server.RunIpcServer(ipc_path_.c_str()));
    std::vector<std::string> received;
    std::atomic<size_t> recv_cnt{0};
    ASockIpcClient client;
    ASSERT_TRUE(client.SetPacketDelimiter("--"));
    client.SetCbOnRecvedCompletePacket([&](Context*, const char* data, size_t len) {
        received.push_back(std::string(data, len));
        recv_cnt = received.size();
        return true;
    });
    ASSERT_TRUE(client.InitIpcClient(ipc_path_.c_str()));
    std::vector<std::string> sent;
    for (size_t i = 0; i < 300; i++) {
        sent.push_back(MakePattern(i, i == 100 ? 10 * 1024 * 1024 : i * 13 % 3000));
        const std::string packet = sent.back() + "--";
        ASSERT_TRUE(client.SendToServer(packet.data(), packet.length()));
    }
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == sent.size(); }, 20000));
    client.Disconnect();
    server.StopServer();
    EXPECT_TRUE(received == sent);
}

////////////////////////////////////////////////////////////////////////////////
// SetServerThreadCount
////////////////////////////////////////////////////////////////////////////////
TEST_F(RegressionTest, ServerThreadCountIsChecked) {
    const int port = FreePort();
    TcpEchoServer echo;
    EXPECT_FALSE(echo.server.SetServerThreadCount(0));
    EXPECT_TRUE(echo.server.SetServerThreadCount());
    ASSERT_TRUE(echo.Run(port));
    EXPECT_FALSE(echo.server.SetServerThreadCount(2)); // it is running
    EXPECT_TRUE(IsServing(port));
    echo.server.StopServer();
    EXPECT_TRUE(echo.server.SetServerThreadCount(2));
    ASSERT_TRUE(echo.Run(port));
    EXPECT_TRUE(IsServing(port));
    echo.server.StopServer();
}

// Every client sends many packets. The callbacks of one client must not overlap, and
// its packets must stay in order.
void CheckOrderWithThreads(size_t thread_cnt) {
    const int port = FreePort();
    std::atomic<bool> is_overlapped{false};
    std::mutex lock;
    std::vector<uint64_t> running; // connections whose callback is running
    ASockTcpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        const uint64_t id = ctx_ptr->connection_id;
        {
            std::lock_guard<std::mutex> guard(lock);
            if (std::find(running.begin(), running.end(), id) != running.end()) {
                is_overlapped = true;
            }
            running.push_back(id);
        }
        const bool is_ok = server.SendData(ctx_ptr, data, len);
        std::lock_guard<std::mutex> guard(lock);
        running.erase(std::find(running.begin(), running.end(), id));
        return is_ok;
    });
    ASSERT_TRUE(server.SetServerThreadCount(thread_cnt));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    std::atomic<int> ok_cnt{0};
    std::vector<std::thread> clients;
    for (size_t c = 0; c < 8; c++) {
        clients.push_back(std::thread([&, c] {
            RawSocket peer;
            if (!peer.Connect(port)) {
                return;
            }
            std::string packets;
            for (size_t i = 0; i < 2000; i++) {
                packets += MakePacket(MakePattern(c + i, i % 50 + 1));
            }
            std::thread sender([&] { peer.Send(packets); });
            ok_cnt += (RecvAll(peer, packets.length()) == packets);
            sender.join();
        }));
    }
    for (std::thread& client : clients) {
        client.join();
    }
    EXPECT_EQ(ok_cnt, 8);
    EXPECT_FALSE(is_overlapped);
    server.StopServer();
}
TEST_F(RegressionTest, OneServerThreadKeepsOrder) { CheckOrderWithThreads(1); }
TEST_F(RegressionTest, ServerThreadsKeepOrder) { CheckOrderWithThreads(4); }

// More threads than clients
TEST_F(RegressionTest, ManyServerThreads) { CheckOrderWithThreads(32); }

TEST_F(RegressionTest, UdpIgnoresServerThreadCount) {
    const unsigned short port = FreePort(SOCK_DGRAM);
    std::atomic<int> running_cnt{0};
    std::atomic<bool> is_overlapped{false};
    std::atomic<int> recv_cnt{0};
    ASockUdpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        if (++running_cnt > 1) {
            is_overlapped = true;
        }
        SleepMs(5);
        running_cnt--;
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(server.SetServerThreadCount(4));
    ASSERT_TRUE(server.RunUdpServer(LOCAL_IP, port, 1024));
    RawSocket peers[4];
    for (RawSocket& peer : peers) {
        ASSERT_TRUE(peer.Connect(port, SOCK_DGRAM));
    }
    for (int i = 0; i < 5; i++) {
        for (RawSocket& peer : peers) {
            peer.Send(MakePacket("x"));
        }
    }
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 20; }));
    EXPECT_FALSE(is_overlapped);
    server.StopServer();
}

TEST_F(RegressionTest, ServerThreadsClientsComeAndGo) {
    const int port = FreePort();
    DisconnectServer test;
    test.server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        test.recv_cnt++;
        return test.server.SendData(ctx_ptr, data, len);
    });
    ASSERT_TRUE(test.server.SetServerThreadCount(4));
    ASSERT_TRUE(test.server.RunTcpServer(LOCAL_IP, port));
    std::atomic<bool> is_stop{false};
    std::thread killer([&] { // sends to and disconnects some of the clients
        for (size_t i = 0; !is_stop; i++) {
            uint64_t id = 0;
            {
                std::lock_guard<std::mutex> guard(test.lock);
                if (!test.connected.empty()) {
                    id = test.connected.back();
                }
            }
            test.server.SendDataById(id, "x", 1);
            if (i % 3 == 0) {
                test.server.DisconnectById(id);
            }
            SleepMs(1);
        }
    });
    std::vector<std::thread> clients;
    for (int t = 0; t < 6; t++) {
        clients.push_back(std::thread([&, t] {
            for (int i = 0; i < 100; i++) {
                RawSocket peer;
                if (peer.Connect(port)) {
                    peer.Send(MakePacket("hello"));
                    char buffer[16];
                    peer.Recv(buffer, sizeof(buffer), 1000);
                    if ((i + t) % 2 == 0) {
                        peer.CloseHard();
                    }
                }
            }
        }));
    }
    for (std::thread& client : clients) {
        client.join();
    }
    is_stop = true;
    killer.join();
    EXPECT_TRUE(WaitFor([&] { return test.server.GetCountOfClients() == 0; }));
    EXPECT_TRUE(WaitFor([&] {
        return test.Count(test.connected) == test.Count(test.disconnected);
    }));
    std::sort(test.connected.begin(), test.connected.end());
    std::sort(test.disconnected.begin(), test.disconnected.end());
    EXPECT_GT(test.connected.size(), 0u);
    EXPECT_TRUE(test.connected == test.disconnected); // each of them exactly once
    test.server.StopServer();
}

// The peer sends a packet and resets the connection, while the server still has data to send.
// Windows : one thread gets the packet, another one the failed send.
TEST_F(RegressionTest, ServerThreadsNoPacketAfterDisconnected) {
    const int port = FreePort();
    const std::string data = MakePattern(1, 60000);
    std::mutex lock;
    std::set<uint64_t> disconnected;
    std::atomic<int> late_cnt{0};
    ASockTcpServer server;
    server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        for (int i = 0; i < 200 && server.SendData(ctx_ptr, data.data(), data.length()); i++) {
        }
    });
    server.SetCbOnClientDisconnected([&](Context* ctx_ptr) {
        std::lock_guard<std::mutex> guard(lock);
        disconnected.insert(ctx_ptr->connection_id);
    });
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
        std::lock_guard<std::mutex> guard(lock);
        if (disconnected.count(ctx_ptr->connection_id) > 0) {
            late_cnt++;
        }
        return true;
    });
    ASSERT_TRUE(server.SetServerThreadCount(8));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    std::vector<std::thread> clients;
    for (int t = 0; t < 8; t++) {
        clients.push_back(std::thread([&] {
            for (int i = 0; i < 50; i++) {
                RawSocket peer;
                if (peer.Connect(port)) {
                    char buffer[16];
                    peer.Recv(buffer, sizeof(buffer), 1000);
                    SleepMs(1);
                    peer.Send(MakePacket("x"));
                    const auto until = std::chrono::steady_clock::now() +
                                       std::chrono::microseconds(i * 3);
                    while (std::chrono::steady_clock::now() < until) {
                    }
                    peer.CloseHard();
                }
            }
        }));
    }
    for (std::thread& client : clients) {
        client.join();
    }
    EXPECT_TRUE(WaitFor([&] { return server.GetCountOfClients() == 0; }));
    server.StopServer();
    EXPECT_GT(disconnected.size(), 0u);
    EXPECT_EQ(late_cnt, 0);
}

TEST_F(RegressionTest, ServerThreadsStopInCallback) {
    const int port = FreePort();
    std::atomic<int> stop_at{0};
    std::atomic<int> recv_cnt{0};
    ASockTcpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        if (++recv_cnt == stop_at) {
            server.StopServer();
            EXPECT_FALSE(server.SetServerThreadCount(1));
        }
        return true;
    });
    ASSERT_TRUE(server.SetServerThreadCount(4));
    for (int i = 1; i <= 4; i++) { // a different thread stops the server each time
        recv_cnt = 0;
        stop_at = i;
        ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
        RawSocket peers[4];
        for (int p = 0; p < i; p++) {
            ASSERT_TRUE(peers[p].Connect(port));
            peers[p].Send(MakePacket("h"));
            ASSERT_TRUE(WaitFor([&] { return recv_cnt == p + 1; }));
        }
        EXPECT_TRUE(WaitFor([&] { return !server.IsServerRunning(); }));
        server.StopServer();
        for (int p = 0; p < i; p++) {
            EXPECT_TRUE(peers[p].IsClosedByPeer(1000));
        }
    }
}

// The server stops while clients are connecting and sending.
TEST_F(RegressionTest, ServerThreadsStopWhileConnecting) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.SetServerThreadCount(4));
    std::atomic<bool> is_stop{false};
    std::vector<std::thread> clients;
    for (int t = 0; t < 4; t++) {
        clients.push_back(std::thread([&] {
            while (!is_stop) {
                RawSocket peer;
                if (peer.Connect(port)) {
                    peer.Send(MakePacket("hello"));
                } else {
                    SleepMs(1);
                }
            }
        }));
    }
    for (int i = 0; i < 10; i++) {
        EXPECT_TRUE(WaitFor([&] { return echo.Run(port); }));
        SleepMs(20);
        EXPECT_LT(ElapsedMs([&] { echo.server.StopServer(); }), 3000);
        EXPECT_EQ(echo.server.GetCountOfClients(), 0);
    }
    is_stop = true;
    for (std::thread& client : clients) {
        client.join();
    }
}

TEST_F(RegressionTest, ServerThreadsNoHandleLeak) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.SetServerThreadCount(4));
    int before = 0;
    for (int i = 0; i < 12; i++) {
        ASSERT_TRUE(echo.Run(port));
        EXPECT_TRUE(IsServing(port));
        echo.server.StopServer();
        if (i == 1) {
            before = CountOpenHandles();
        }
    }
    EXPECT_LE(CountOpenHandles(), before + 5);
}

// Returns true if the callbacks of 4 clients were running at the same time.
// wait_ms : how long a callback waits for the others. It ends as soon as all 4 are running.
template <typename SERVER>
bool AreCallbacksConcurrent(SERVER& server, const std::function<bool()>& run,
                            const std::function<bool(int)>& send, int wait_ms = 3000) {
    std::atomic<int> running_cnt{0};
    std::atomic<int> max_running_cnt{0};
    std::atomic<int> done_cnt{0};
    server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        const int cnt = ++running_cnt;
        int max_cnt = max_running_cnt;
        while (max_cnt < cnt && !max_running_cnt.compare_exchange_weak(max_cnt, cnt)) {
        }
        WaitFor([&] { return max_running_cnt == 4; }, wait_ms);
        running_cnt--;
        done_cnt++;
        return true;
    });
    EXPECT_TRUE(run());
    for (int i = 0; i < 4; i++) {
        EXPECT_TRUE(send(i));
    }
    EXPECT_TRUE(WaitFor([&] { return done_cnt == 4; }));
    server.StopServer();
    return max_running_cnt == 4;
}

TEST_F(RegressionTest, ServerThreadsRunCallbacksAtTheSameTime) {
    for (const size_t thread_cnt : {0, 1, 4}) { // 0 : not called
        const int port = FreePort();
        ASockTcpServer server;
        RawSocket peers[4];
        if (thread_cnt > 0) {
            ASSERT_TRUE(server.SetServerThreadCount(thread_cnt));
        } else if (asock::GetCpuCoreCount() < 4) {
            continue; // not enough cpu cores
        }
        EXPECT_EQ(AreCallbacksConcurrent(server,
            [&] { return server.RunTcpServer(LOCAL_IP, port); },
            [&](int i) {
                const bool is_ok = peers[i].Connect(port);
                peers[i].Send(MakePacket("x"));
                return is_ok;
            }, thread_cnt == 1 ? 300 : 3000), thread_cnt != 1);
    }
}

TEST_F(RegressionTest, ServerThreadsIpc) {
    ASockIpcServer server;
    ASockIpcClient clients[4];
    ASSERT_TRUE(server.SetServerThreadCount(4));
    EXPECT_TRUE(AreCallbacksConcurrent(server,
        [&] { return server.RunIpcServer(ipc_path_.c_str()); },
        [&](int i) {
            clients[i].SetCbOnRecvedCompletePacket(
                [](Context*, const char*, size_t) { return true; });
            return clients[i].InitIpcClient(ipc_path_.c_str()) &&
                   clients[i].SendToServer("x", 1);
        }));
    for (ASockIpcClient& client : clients) {
        client.Disconnect();
    }
    EXPECT_FALSE(IpcFileExists());
}

// The callback of one client takes long : new clients are still accepted and served.
TEST_F(RegressionTest, ServerThreadsServeOthersWhileOneIsBusy) {
    for (int busy = 0; busy < 4; busy++) { // on linux, a different thread each time
        const int port = FreePort();
        std::atomic<bool> is_busy{false};
        std::atomic<bool> is_released{false};
        ASockTcpServer server;
        server.SetCbOnRecvedCompletePacket(
            [&](Context* ctx_ptr, const char* data, size_t len) {
                if (std::string(data, len) == "busy") {
                    is_busy = true;
                    WaitFor([&] { return is_released.load(); });
                }
                return server.SendData(ctx_ptr, data, len);
            });
        ASSERT_TRUE(server.SetServerThreadCount(4));
        ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
        RawSocket peers[4];
        for (int i = 0; i <= busy; i++) {
            ASSERT_TRUE(peers[i].Connect(port));
            ASSERT_TRUE(WaitFor([&] { return server.GetCountOfClients() == i + 1; }));
        }
        peers[busy].Send(MakePacket("busy"));
        ASSERT_TRUE(WaitFor([&] { return is_busy.load(); }));
        for (int i = 0; i < 3; i++) {
            EXPECT_TRUE(IsServing(port));
        }
        is_released = true;
        EXPECT_TRUE(RecvAll(peers[busy], MakePacket("busy").length()) == MakePacket("busy"));
        server.StopServer();
    }
}

// Programs that do not protect their data rely on this.
TEST_F(RegressionTest, OneServerThreadRunsCallbacksOneByOne) {
    const int port = FreePort();
    ASockTcpServer server;
    ASSERT_TRUE(server.SetServerThreadCount(1));
    RawSocket peers[4];
    std::atomic<int> running_cnt{0};
    std::atomic<bool> is_overlapped{false};
    std::atomic<int> done_cnt{0};
    const auto callback = [&] {
        if (++running_cnt > 1) {
            is_overlapped = true;
        }
        SleepMs(20);
        running_cnt--;
        done_cnt++;
    };
    server.SetCbOnClientConnected([&](Context*) { callback(); });
    server.SetCbOnClientDisconnected([&](Context*) { callback(); });
    server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        callback();
        return true;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    for (RawSocket& peer : peers) {
        ASSERT_TRUE(peer.Connect(port));
        peer.Send(MakePacket("x"));
    }
    ASSERT_TRUE(WaitFor([&] { return done_cnt == 8; }));
    for (RawSocket& peer : peers) {
        peer.Close();
    }
    EXPECT_TRUE(WaitFor([&] { return done_cnt == 12; }));
    EXPECT_FALSE(is_overlapped);
    server.StopServer();
}

////////////////////////////////////////////////////////////////////////////////
// Sending and receiving without copying
////////////////////////////////////////////////////////////////////////////////
// The bytes must be the same on every platform.
TEST_F(RegressionTest, HeaderIsBigEndian) {
    const struct {
        size_t len;
        unsigned char bytes[4];
    } cases[] = {
        {0, {0x00, 0x00, 0x00, 0x00}},
        {1, {0x00, 0x00, 0x00, 0x01}},
        {127, {0x00, 0x00, 0x00, 0x7F}},
        {128, {0x00, 0x00, 0x00, 0x80}}, // negative if char is signed
        {255, {0x00, 0x00, 0x00, 0xFF}},
        {256, {0x00, 0x00, 0x01, 0x00}},
        {1400, {0x00, 0x00, 0x05, 0x78}},
        {0x00808080, {0x00, 0x80, 0x80, 0x80}},
        {0x01020304, {0x01, 0x02, 0x03, 0x04}},
        {asock::MAX_PROTOCOL_DATA_LEN, {0x3B, 0x9A, 0xC9, 0xFF}},
    };
    for (const auto& item : cases) {
        asock::ST_HEADER header;
        asock::BuildHeader(&header, item.len);
        EXPECT_EQ(memcmp(&header, item.bytes, sizeof(item.bytes)), 0) << item.len;
        // not aligned
        char buffer[1 + sizeof(item.bytes)];
        memcpy(buffer + 1, item.bytes, sizeof(item.bytes));
        EXPECT_EQ(asock::ParseHeader(buffer + 1), item.len);
    }
}

// Packets that continue at the front of the receive buffer
TEST_F(RegressionTest, PacketsWrapAroundTheBuffer) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.RunTcpServer(LOCAL_IP, port, 64));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    std::string stream;
    const size_t packet_cnt = 2000;
    for (size_t i = 0; i < packet_cnt; i++) {
        stream += MakePacket(MakePattern(i, i % 41));
    }
    std::thread sender([&] { peer.Send(stream); });
    const std::string received = RecvAll(peer, stream.length());
    sender.join();
    EXPECT_TRUE(received == stream);
    EXPECT_EQ(echo.recv_cnt, packet_cnt);
    echo.server.StopServer();
}

// Is the packet still in the receive buffer, or was it copied? The unread data follows it.
bool IsInRecvBuffer(Context* ctx_ptr, const char* data, size_t len) {
    return data + len == ctx_ptr->GetBuffer()->GetUnReadDataPtr();
}

// Many packets that end at every position of the receive buffer
std::string MakePacketStream(size_t packet_cnt, size_t max_len) {
    std::string stream;
    for (size_t i = 0; i < packet_cnt; i++) {
        stream += MakePacket(MakePattern(i, i % (max_len + 1)));
    }
    return stream;
}

TEST_F(RegressionTest, ServerDoesNotCopyRecvedPackets) {
    const int port = FreePort();
    const std::string stream = MakePacketStream(3000, 60);
    std::string received;
    size_t copied_cnt = 0;
    std::atomic<size_t> recv_cnt{0};
    ASockTcpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        received += MakePacket(std::string(data, len));
        if (!IsInRecvBuffer(ctx_ptr, data, len)) {
            copied_cnt++;
        }
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port, 64));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(stream);
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 3000; }));
    server.StopServer();
    EXPECT_TRUE(received == stream);
    EXPECT_EQ(copied_cnt, 0u);
}

TEST_F(RegressionTest, ClientDoesNotCopyRecvedPackets) {
    const unsigned short port = FreePort();
    const std::string stream = MakePacketStream(3000, 60);
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    std::string received;
    size_t copied_cnt = 0;
    std::atomic<size_t> recv_cnt{0};
    ASockTcpClient client;
    client.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        received += MakePacket(std::string(data, len));
        if (!IsInRecvBuffer(ctx_ptr, data, len)) {
            copied_cnt++;
        }
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port, 10, 64));
    RawSocket peer(listener.Accept());
    peer.Send(stream);
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 3000; }));
    client.Disconnect();
    EXPECT_TRUE(received == stream);
    EXPECT_EQ(copied_cnt, 0u);
}

// Slower than the sender : its socket buffer is full again and again.
std::string RecvSlowly(RawSocket& peer, size_t len) {
    std::string received;
    while (received.length() < len) {
        SleepMs(1);
        const std::string part = RecvAll(peer, std::min<size_t>(len - received.length(), 100000));
        if (part.empty()) {
            break;
        }
        received += part;
    }
    return received;
}

// The first packets fill the socket buffer. The last ones are sent while the peer
// makes room in it.
void PauseBeforeLastPackets(size_t index) {
    if (index >= 250) {
        SleepMs(2);
    }
}

// The peer receives slowly while packets are still being sent : some are sent
// partially, the rest later. The following packets must not overtake them.
TEST_F(RegressionTest, ServerKeepsOrderIfPeerIsSlow) {
    const int port = FreePort();
    std::string expected;
    std::vector<std::string> packets;
    for (size_t i = 0; i < 300; i++) {
        packets.push_back(MakePattern(i, (i % 3 == 0) ? 100000 : i));
        expected += MakePacket(packets.back());
    }
    std::atomic<int> failed_cnt{0};
    std::atomic<bool> is_done{false};
    ASockTcpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
        for (size_t i = 0; i < packets.size(); i++) {
            PauseBeforeLastPackets(i);
            if (!server.SendData(ctx_ptr, packets[i].data(), packets[i].length())) {
                failed_cnt++;
            }
        }
        is_done = true;
        return true;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(MakePacket("go"));
    SleepMs(20);
    EXPECT_TRUE(RecvSlowly(peer, expected.length()) == expected);
    EXPECT_TRUE(WaitFor([&] { return is_done.load(); }));
    EXPECT_EQ(failed_cnt, 0);
    server.StopServer();
}

TEST_F(RegressionTest, ClientKeepsOrderIfPeerIsSlow) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    ASockTcpClient client;
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    std::string expected;
    std::vector<std::string> packets;
    for (size_t i = 0; i < 300; i++) {
        packets.push_back(MakePattern(i, (i % 3 == 0) ? 100000 : i));
        expected += MakePacket(packets.back());
    }
    std::string received;
    std::thread receiver([&] {
        SleepMs(20);
        received = RecvSlowly(peer, expected.length());
    });
    for (size_t i = 0; i < packets.size(); i++) {
        PauseBeforeLastPackets(i);
        EXPECT_TRUE(client.SendToServer(packets[i].data(), packets[i].length()));
    }
    receiver.join();
    EXPECT_TRUE(received == expected);
    client.Disconnect();
}

////////////////////////////////////////////////////////////////////////////////
// OnSendReady()
////////////////////////////////////////////////////////////////////////////////
// Sends many packets : stops if one is refused, and goes on in OnSendReady().
class PacketStream {
  public:
    explicit PacketStream(size_t cnt) {
        for (size_t i = 0; i < cnt; i++) {
            packets_.push_back(MakePattern(i, (i % 3 == 0) ? 100000 : i));
            expected += MakePacket(packets_.back());
        }
    }
    void SendMore(const std::function<bool(const std::string&)>& send) {
        for (; next_ < packets_.size(); next_++) {
            if (!send(packets_[next_])) {
                refused_cnt++;
                return;
            }
        }
    }
    std::string expected;
    std::atomic<int> refused_cnt{0};
  private:
    std::vector<std::string> packets_;
    size_t next_{0};
};

// Counts callbacks that run at the same time as another one.
class OverlapChecker {
  public:
    void Run(const std::function<void()>& callback) {
        if (is_running_.exchange(true)) {
            overlap_cnt++;
        }
        callback();
        is_running_ = false;
    }
    std::atomic<int> overlap_cnt{0};
  private:
    std::atomic<bool> is_running_{false};
};

TEST_F(RegressionTest, SendReadyServer) {
    const int port = FreePort();
    PacketStream stream(300);
    OverlapChecker checker;
    std::atomic<int> ready_cnt{0};
    std::atomic<bool> is_disconnected{false};
    ASockTcpServer server;
    const auto send_more = [&](Context* ctx_ptr) {
        stream.SendMore([&](const std::string& data) {
            return server.SendData(ctx_ptr, data.data(), data.length());
        });
    };
    server.SetMaxPendingSendSize(1024 * 1024);
    server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        checker.Run([&] { send_more(ctx_ptr); });
    });
    server.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        checker.Run([] { SleepMs(1); });
        return true;
    });
    EXPECT_FALSE(server.SetCbOnSendReady(nullptr));
    EXPECT_TRUE(server.SetCbOnSendReady([&](Context* ctx_ptr) {
        ready_cnt++;
        checker.Run([&] { send_more(ctx_ptr); });
    }));
    server.SetCbOnClientDisconnected([&](Context*) {
        checker.Run([] {});
        is_disconnected = true;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    // The receive callback is running very often meanwhile.
    std::atomic<bool> is_stop{false};
    std::thread sender([&] {
        while (!is_stop) {
            peer.Send(MakePacket("x"));
            SleepMs(1);
        }
    });
    EXPECT_TRUE(RecvSlowly(peer, stream.expected.length()) == stream.expected);
    is_stop = true;
    sender.join();
    peer.Close();
    EXPECT_TRUE(WaitFor([&] { return is_disconnected.load(); }));
    EXPECT_GT(ready_cnt, 0);
    EXPECT_EQ(ready_cnt, stream.refused_cnt); // once for every refused packet
    EXPECT_EQ(checker.overlap_cnt, 0);
    server.StopServer();
}

TEST_F(RegressionTest, SendReadyClient) {
    class StreamClient : public ASockTcpClient {
      public:
        explicit StreamClient(PacketStream& stream) : stream_(stream) {}
        ~StreamClient() override { Disconnect(); }
        void SendMore() {
            stream_.SendMore([this](const std::string& data) {
                return SendToServer(data.data(), data.length());
            });
        }
        std::atomic<int> ready_cnt{0};
      private:
        void OnSendReady(Context*) override {
            ready_cnt++;
            SendMore();
        }
        bool OnRecvedCompleteData(Context*, const char* const, size_t) override {
            SendMore();
            return true;
        }
        PacketStream& stream_;
    };
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    PacketStream stream(300);
    StreamClient client(stream);
    client.SetMaxPendingSendSize(1024 * 1024);
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    peer.Send(MakePacket("go"));
    EXPECT_TRUE(RecvSlowly(peer, stream.expected.length()) == stream.expected);
    EXPECT_GT(client.ready_cnt, 0);
    EXPECT_EQ(client.ready_cnt, stream.refused_cnt);
    client.Disconnect();
}

// Another thread sends, and waits for the callback after each refused packet. The callback
// must not get lost, even if the waiting data is sent while the packet is being refused.
TEST_F(RegressionTest, SendReadyWakesUpOtherThread) {
    const int port = FreePort();
    std::atomic<uint64_t> id{0};
    std::atomic<int> ready_cnt{0};
    ASockTcpServer server;
    server.SetMaxPendingSendSize(1); // refuses every packet while anything is waiting
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) { id = ctx_ptr->connection_id; });
    server.SetCbOnSendReady([&](Context*) { ready_cnt++; });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return id != 0; }));
    PacketStream stream(500);
    std::atomic<bool> is_lost{false};
    std::thread sender([&] {
        while (!is_lost) {
            const int refused_cnt = stream.refused_cnt;
            stream.SendMore([&](const std::string& data) {
                return server.SendDataById(id, data.data(), data.length());
            });
            if (stream.refused_cnt == refused_cnt) {
                return; // everything was sent
            }
            is_lost = !WaitFor([&] { return ready_cnt == stream.refused_cnt; }, 2000);
        }
    });
    EXPECT_TRUE(RecvSlowly(peer, stream.expected.length()) == stream.expected);
    sender.join();
    EXPECT_FALSE(is_lost);
    EXPECT_GT(stream.refused_cnt, 0);
    server.StopServer();
}

TEST_F(RegressionTest, SendReadyWaitsForEnoughRoom) {
    const int port = FreePort();
    const size_t max_size = 1024 * 1024;
    std::atomic<uint64_t> id{0};
    std::atomic<int> ready_cnt{0};
    std::atomic<size_t> ready_size{0};
    ASockTcpServer server;
    server.SetMaxPendingSendSize(max_size);
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) { id = ctx_ptr->connection_id; });
    server.SetCbOnSendReady([&](Context* ctx_ptr) {
        ready_size = ctx_ptr->pending_send_size.load();
        ready_cnt++;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return id != 0; }));
    const std::function<bool(const std::string&)> send = [&](const std::string& data) {
        return server.SendDataById(id, data.data(), data.length());
    };
    // Nothing was refused : not invoked, although data was waiting.
    size_t size = 0;
    std::string expected;
    const std::string data(100000, 'a');
    const auto fill_socket_buffer = [&] {
        expected.clear();
        for (int i = 0; i < 1000 && server.GetPendingSendSizeById(id, &size) && size == 0; i++) {
            EXPECT_TRUE(send(data));
            expected += MakePacket(data);
            SleepMs(1);
        }
    };
    fill_socket_buffer();
    EXPECT_GT(size, 0u);
    EXPECT_TRUE(RecvAll(peer, expected.length()) == expected);
    EXPECT_TRUE(WaitFor([&] { return server.GetPendingSendSizeById(id, &size) && size == 0; }));
    SleepMs(50);
    EXPECT_EQ(ready_cnt, 0);
    // The limit was reached : invoked if half of it is free again.
    // The system may still take some of the waiting data : repeat it until it does not.
    int former_cnt = 0;
    expected.clear();
    do {
        former_cnt = ready_cnt;
        expected += SendUntilRefused(send, 10000, 100000);
        SleepMs(50);
    } while (ready_cnt != former_cnt);
    ASSERT_FALSE(expected.empty());
    EXPECT_FALSE(send(data)); // refused again : still invoked only once
    SleepMs(50);
    EXPECT_EQ(ready_cnt, former_cnt);
    EXPECT_TRUE(RecvAll(peer, expected.length()) == expected);
    EXPECT_TRUE(WaitFor([&] { return server.GetPendingSendSizeById(id, &size) && size == 0; }));
    EXPECT_TRUE(WaitFor([&] { return ready_cnt == former_cnt + 1; }));
    EXPECT_LE(ready_size, max_size / 2);
    // A large packet : not much is waiting, but it is accepted only if nothing is waiting.
    fill_socket_buffer();
    const std::string large(max_size, 'b');
    EXPECT_FALSE(send(large));
    EXPECT_TRUE(RecvAll(peer, expected.length()) == expected);
    EXPECT_TRUE(WaitFor([&] { return ready_cnt == former_cnt + 2; }));
    EXPECT_EQ(ready_size, 0u);
    EXPECT_TRUE(send(large));
    EXPECT_TRUE(RecvAll(peer, MakePacket(large).length()) == MakePacket(large));
    // The connection is lost : not invoked any more.
    do {
        former_cnt = ready_cnt;
        SendUntilRefused(send, 10000, 100000);
        SleepMs(50);
    } while (ready_cnt != former_cnt);
    peer.CloseHard();
    EXPECT_TRUE(WaitFor([&] { return server.GetCountOfClients() == 0; }));
    SleepMs(50);
    EXPECT_EQ(ready_cnt, former_cnt);
    server.StopServer();
}

// Closing the connection within the callback
TEST_F(RegressionTest, DisconnectInSendReady) {
    const int port = FreePort();
    std::atomic<int> disconnected_cnt{0};
    std::atomic<int> ready_cnt{0};
    ASockTcpServer server;
    server.SetMaxPendingSendSize(1024 * 1024);
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    std::atomic<bool> is_refused{false};
    server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        is_refused = !SendUntilRefused([&](const std::string& data) {
            return server.SendData(ctx_ptr, data.data(), data.length());
        }, 10000, 100000).empty();
    });
    server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; });
    server.SetCbOnSendReady([&](Context* ctx_ptr) {
        ready_cnt++;
        EXPECT_TRUE(server.DisconnectById(ctx_ptr->connection_id));
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return is_refused.load(); }));
    RecvAll(peer, 100 * 1024 * 1024); // until the server closes the connection
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }));
    EXPECT_EQ(ready_cnt, 1);
    server.StopServer();

    const unsigned short client_port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(client_port));
    ASockTcpClient client;
    client.SetMaxPendingSendSize(1024 * 1024);
    client.SetCbOnSendReady([&](Context*) {
        ready_cnt++;
        client.Disconnect();
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, client_port));
    RawSocket client_peer(listener.Accept());
    ASSERT_FALSE(SendUntilRefused([&](const std::string& data) {
        return client.SendToServer(data.data(), data.length());
    }, 10000, 100000).empty());
    RecvAll(client_peer, 100 * 1024 * 1024);
    EXPECT_TRUE(WaitFor([&] { return !client.IsConnected(); }));
    EXPECT_EQ(ready_cnt, 2);
    client.Disconnect();
}

////////////////////////////////////////////////////////////////////////////////
// files
////////////////////////////////////////////////////////////////////////////////
// What the callbacks of one side have reported
class FileLog {
  public:
    struct Entry {
        std::string what; // "offered", "received", "sent" or "disconnected"
        asock::FileInfo file;
        bool is_ok;
    };
    // folder : prefix of the received files. Empty : refuse all.
    template <typename Peer>
    void Watch(Peer& peer, const std::string& folder) {
        peer.SetCbOnFileOffered([this, folder](Context*, const asock::FileInfo& file) {
            Add("offered", file, true);
            return folder.empty() ? folder : folder + file.name;
        });
        peer.SetCbOnFileReceived([this](Context*, const asock::FileInfo& file, bool is_ok) {
            Add("received", file, is_ok);
        });
        peer.SetCbOnFileSent([this](Context*, const asock::FileInfo& file, bool is_ok) {
            Add("sent", file, is_ok);
        });
    }
    void Add(const std::string& what, const asock::FileInfo& file, bool is_ok) {
        std::lock_guard<std::mutex> lock(lock_);
        entries_.push_back({what, file, is_ok});
    }
    std::vector<Entry> Get(const std::string& what = "") {
        std::lock_guard<std::mutex> lock(lock_);
        std::vector<Entry> result;
        for (const Entry& entry : entries_) {
            if (what.empty() || entry.what == what) {
                result.push_back(entry);
            }
        }
        return result;
    }
    bool WaitForCount(const std::string& what, size_t cnt, int timeout_ms = 20000) {
        return WaitFor([&] { return Get(what).size() >= cnt; }, timeout_ms);
    }
  private:
    std::mutex lock_;
    std::vector<Entry> entries_;
};

class FileTransferTest : public RegressionTest {
  protected:
    void TearDown() override {
        for (const std::string& path : paths_) {
            RemoveFile(path);
        }
        RegressionTest::TearDown();
    }
    // It is deleted at the end of the test.
    std::string Path(const std::string& name) {
        paths_.push_back("asock.transfer." + std::to_string(ProcessId()) + "." + name);
        return paths_.back();
    }
    std::string Create(const std::string& name, const std::string& data) {
        const std::string path = Path(name);
        std::ofstream(path, std::ios::binary) << data;
        return path;
    }
    // The receiver saves it as "to.<name of the sent file>".
    std::string Received(const std::string& sent_path) {
        paths_.push_back("to." + sent_path);
        return paths_.back();
    }
    static std::string Load(const std::string& path) {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    // The number of temporary files that exist for this path
    static int CountParts(const std::string& path) {
        int cnt = 0;
        for (int i = 0; i < 2000; i++) {
            cnt += FileExists(path + "." + std::to_string(i) + ".part") ? 1 : 0;
        }
        return cnt;
    }
    std::vector<std::string> paths_;
};

// The server must be the last member : it is destroyed first.
struct FileServer {
    FileLog log;
    std::atomic<uint64_t> client_id{0};
    std::atomic<size_t> recv_cnt{0};
    ASockTcpServer server;

    explicit FileServer(const std::string& folder = "to.") {
        log.Watch(server, folder);
        server.SetCbOnClientConnected([this](Context* ctx_ptr) {
            client_id = ctx_ptr->connection_id;
        });
        server.SetCbOnClientDisconnected([this](Context*) {
            log.Add("disconnected", asock::FileInfo(), true);
        });
        server.SetCbOnRecvedCompletePacket([this](Context*, const char*, size_t) {
            recv_cnt++;
            return true;
        });
    }
    ~FileServer() { server.StopServer(); } // the threads must not use a half destroyed object
};
struct FileClient {
    FileLog log;
    std::atomic<size_t> recv_cnt{0};
    ASockTcpClient client;

    explicit FileClient(const std::string& folder = "to.") {
        log.Watch(client, folder);
        client.SetCbOnDisconnectedFromServer([this] {
            log.Add("disconnected", asock::FileInfo(), true);
        });
        client.SetCbOnRecvedCompletePacket([this](Context*, const char*, size_t) {
            recv_cnt++;
            return true;
        });
    }
    ~FileClient() { client.Disconnect(); }
};

// Both directions at the same time, with packets between the pieces.
TEST_F(FileTransferTest, BothDirections) {
    const unsigned short port = FreePort();
    FileServer peer;
    FileClient me;
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
    ASSERT_TRUE(WaitFor([&] { return peer.client_id != 0; }));
    std::vector<std::string> from_client;
    std::vector<std::string> from_server;
    for (size_t size : {0, 1, 65535, 65536, 65537, 5000000, 10}) {
        const std::string data = MakePattern(size, size);
        from_client.push_back(Create("c" + std::to_string(size), data));
        from_server.push_back(Create("s" + std::to_string(size), data));
        ASSERT_TRUE(me.client.SendFileToServer("./" + from_client.back()))
            << me.client.GetLastErrMsg();
        ASSERT_TRUE(peer.server.SendFileById(peer.client_id, from_server.back()))
            << peer.server.GetLastErrMsg();
        ASSERT_TRUE(me.client.SendToServer("packet", 6));
        ASSERT_TRUE(peer.server.SendDataById(peer.client_id, "packet", 6));
    }
    const size_t cnt = from_client.size();
    ASSERT_TRUE(me.log.WaitForCount("sent", cnt));
    ASSERT_TRUE(peer.log.WaitForCount("sent", cnt));
    EXPECT_TRUE(WaitFor([&] { return me.recv_cnt == cnt && peer.recv_cnt == cnt; }));
    for (size_t i = 0; i < cnt; i++) {
        for (bool is_client : {true, false}) {
            const std::string& path = (is_client ? from_client : from_server)[i];
            const auto sent = is_client ? me.log.Get("sent")[i] : peer.log.Get("sent")[i];
            const auto offered = is_client ? peer.log.Get("offered")[i] : me.log.Get("offered")[i];
            const auto received = is_client ? peer.log.Get("received")[i] :
                                              me.log.Get("received")[i];
            EXPECT_TRUE(sent.is_ok) << path;
            EXPECT_TRUE(received.is_ok) << path;
            EXPECT_EQ(sent.file.path, (is_client ? "./" : "") + path);
            EXPECT_EQ(offered.file.path, "");
            EXPECT_EQ(received.file.path, Received(path));
            for (const asock::FileInfo& file : {sent.file, offered.file, received.file}) {
                EXPECT_EQ(file.id, i + 1);
                EXPECT_EQ(file.name, path);
                EXPECT_EQ(file.size, Load(path).size());
            }
            EXPECT_TRUE(Load(Received(path)) == Load(path)) << path;
            EXPECT_EQ(CountParts(Received(path)), 0);
        }
    }
}

TEST_F(FileTransferTest, Ipc) {
    class Server : public ASockIpcServer {
      public:
        ~Server() override { StopServer(); }
        std::atomic<int> saved_cnt{0};
      private:
        std::string OnFileOffered(Context*, const asock::FileInfo& file) override {
            return "to." + file.name;
        }
        void OnFileReceived(Context*, const asock::FileInfo&, bool is_ok) override {
            saved_cnt += is_ok ? 1 : 100;
        }
    };
    class Client : public ASockIpcClient {
      public:
        ~Client() override { Disconnect(); }
        std::atomic<int> sent_cnt{0};
      private:
        void OnFileSent(Context*, const asock::FileInfo&, bool is_ok) override {
            sent_cnt += is_ok ? 1 : 100;
        }
    };
    Server server;
    Client client;
    ASSERT_TRUE(server.RunIpcServer(ipc_path_.c_str())) << server.GetLastErrMsg();
    ASSERT_TRUE(client.InitIpcClient(ipc_path_.c_str())) << client.GetLastErrMsg();
    const std::string path = Create("ipc", MakePattern(1, 1000000));
    ASSERT_TRUE(client.SendFileToServer(path));
    EXPECT_TRUE(WaitFor([&] { return client.sent_cnt == 1; }));
    EXPECT_EQ(server.saved_cnt, 1);
    EXPECT_TRUE(Load(Received(path)) == Load(path));
}

// The default : nobody can store files here without permission.
TEST_F(FileTransferTest, RefusedByDefault) {
    const unsigned short port = FreePort();
    TcpEchoServer echo;
    FileClient me;
    ASSERT_TRUE(echo.Run(port));
    ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
    const std::string large = Create("large", MakePattern(1, 20000000));
    const std::string tiny = Create("small", "x");
    for (const std::string& path : {large, tiny, large}) {
        ASSERT_TRUE(me.client.SendFileToServer(path));
    }
    ASSERT_TRUE(me.log.WaitForCount("sent", 3));
    const auto sent = me.log.Get("sent");
    for (size_t i = 0; i < sent.size(); i++) {
        EXPECT_EQ(sent[i].file.id, i + 1);
        EXPECT_FALSE(sent[i].is_ok);
    }
    ASSERT_TRUE(me.client.SendToServer("hi", 2)); // the connection is still usable
    EXPECT_TRUE(WaitFor([&] { return me.recv_cnt == 1; }));
    EXPECT_TRUE(me.log.Get("disconnected").empty());
    echo.server.StopServer(); // it uses the default callbacks
}

TEST_F(FileTransferTest, ReceiverCanNotSave) {
    const unsigned short port = FreePort();
    FileServer peer("no_such_folder/");
    FileClient me;
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
    ASSERT_TRUE(me.client.SendFileToServer(Create("a", MakePattern(1, 3000000))));
    ASSERT_TRUE(me.client.SendFileToServer(Create("b", "b")));
    ASSERT_TRUE(me.log.WaitForCount("sent", 2));
    ASSERT_TRUE(peer.log.WaitForCount("received", 2));
    for (int i = 0; i < 2; i++) {
        EXPECT_FALSE(me.log.Get("sent")[i].is_ok);
        EXPECT_FALSE(peer.log.Get("received")[i].is_ok);
    }
    EXPECT_NE(peer.server.GetLastErrMsg().find("no_such_folder"), std::string::npos);
    EXPECT_TRUE(me.log.Get("disconnected").empty());
}

TEST_F(FileTransferTest, SenderCanNotReadEverything) {
    const unsigned short port = FreePort();
    const std::string large = Create("large", MakePattern(1, 30000000));
    const std::string tiny = Create("small", "small");
    FileServer peer;
    std::atomic<bool> is_shorter{false};
    peer.server.SetCbOnFileOffered([&](Context*, const asock::FileInfo& file) {
        WaitFor([&] { return is_shorter.load(); }); // the system can not store so much
        return Received(file.name);
    });
    FileClient me;
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
    ASSERT_TRUE(me.client.SendFileToServer(large));
    ASSERT_TRUE(me.client.SendFileToServer(tiny));
    std::ofstream(large, std::ios::binary | std::ios::trunc) << "short";
    is_shorter = true;
    ASSERT_TRUE(me.log.WaitForCount("sent", 2));
    ASSERT_TRUE(peer.log.WaitForCount("received", 2));
    EXPECT_FALSE(me.log.Get("sent")[0].is_ok);
    EXPECT_FALSE(peer.log.Get("received")[0].is_ok);
    EXPECT_TRUE(me.log.Get("sent")[1].is_ok);
    EXPECT_TRUE(peer.log.Get("received")[1].is_ok);
    EXPECT_FALSE(FileExists("to." + large));
    EXPECT_EQ(CountParts("to." + large), 0);
    EXPECT_EQ(Load("to." + tiny), "small");
}

// The user gets the result of every file, before the disconnected callback.
TEST_F(FileTransferTest, ConnectionIsLost) {
    for (bool is_client_sending : {true, false}) {
        const unsigned short port = FreePort();
        const std::string large = Create("large", MakePattern(1, 100000000));
        const std::string tiny = Create("small", "small");
        Received(large);
        FileServer peer;
        FileClient me;
        ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
        ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
        ASSERT_TRUE(WaitFor([&] { return peer.client_id != 0; }));
        for (const std::string& path : {large, tiny}) {
            ASSERT_TRUE(is_client_sending ? me.client.SendFileToServer(path) :
                                            peer.server.SendFileById(peer.client_id, path));
        }
        FileLog& sender = is_client_sending ? me.log : peer.log;
        FileLog& receiver = is_client_sending ? peer.log : me.log;
        ASSERT_TRUE(receiver.WaitForCount("offered", 1));
        ASSERT_TRUE(peer.server.DisconnectById(peer.client_id));
        ASSERT_TRUE(sender.WaitForCount("disconnected", 1));
        ASSERT_TRUE(receiver.WaitForCount("disconnected", 1));
        const auto sent = sender.Get();
        ASSERT_EQ(sent.size(), 3u);
        EXPECT_EQ(sent[0].what + sent[1].what + sent[2].what, "sentsentdisconnected");
        EXPECT_EQ(sent[0].file.path, large);
        EXPECT_EQ(sent[1].file.path, tiny);
        EXPECT_FALSE(sent[0].is_ok);
        EXPECT_FALSE(sent[1].is_ok);
        const auto received = receiver.Get();
        ASSERT_EQ(received.size(), 3u);
        EXPECT_EQ(received[1].what + received[2].what, "receiveddisconnected");
        EXPECT_FALSE(received[1].is_ok);
        EXPECT_FALSE(FileExists("to." + large));
        EXPECT_EQ(CountParts("to." + large), 0);
    }
}

// No callbacks, and no temporary files are left.
TEST_F(FileTransferTest, StopWhileSending) {
    for (bool is_server_stopped : {true, false}) {
        const unsigned short port = FreePort();
        const std::string large = Create("large", MakePattern(1, 100000000));
        FileServer peer;
        FileClient me;
        ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
        ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
        ASSERT_TRUE(WaitFor([&] { return peer.client_id != 0; }));
        ASSERT_TRUE(me.client.SendFileToServer(large));
        ASSERT_TRUE(peer.server.SendFileById(peer.client_id, large));
        ASSERT_TRUE(peer.log.WaitForCount("offered", 1));
        ASSERT_TRUE(me.log.WaitForCount("offered", 1));
        if (is_server_stopped) {
            peer.server.StopServer();
            EXPECT_EQ(peer.log.Get().size(), 1u);
            EXPECT_TRUE(me.log.WaitForCount("disconnected", 1));
        } else {
            me.client.Disconnect();
            EXPECT_EQ(me.log.Get().size(), 1u);
            EXPECT_TRUE(peer.log.WaitForCount("disconnected", 1));
        }
        EXPECT_FALSE(me.client.SendFileToServer(large));
        EXPECT_FALSE(peer.server.SendFileById(peer.client_id, large));
        me.client.Disconnect();
        peer.server.StopServer();
        EXPECT_FALSE(FileExists("to." + large));
        EXPECT_EQ(CountParts("to." + large), 0);
    }
}

// The file is not loaded into memory if the peer does not receive.
TEST_F(FileTransferTest, MemoryIsLimited) {
    const int port = FreePort();
    FileServer peer;
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    RawSocket silent;
    ASSERT_TRUE(silent.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return peer.client_id != 0; }));
    ASSERT_TRUE(peer.server.SendFileById(peer.client_id,
                                         Create("large", MakePattern(1, 50000000))));
    size_t max_size = 0;
    for (int i = 0; i < 50; i++) {
        size_t size = 0;
        ASSERT_TRUE(peer.server.GetPendingSendSizeById(peer.client_id, &size));
        max_size = size > max_size ? size : max_size;
        SleepMs(10);
    }
    EXPECT_LT(max_size, 200000u); // may be 0 : the rest is in the buffer of the system
    EXPECT_TRUE(peer.log.Get("sent").empty());
    ASSERT_TRUE(peer.server.SendDataById(peer.client_id, "hi", 2)); // packets are not blocked
}

// Receives one file and the packets between its pieces, more slowly than they are sent.
struct SlowReceiver {
    static const size_t PACKET_CNT = 100; // some may arrive after the file
    std::string begin; // the frame without the header
    std::string data;
    size_t packet_cnt {0};
    bool is_ok {false};
    std::atomic<bool> is_done {false};

    void Run(RawSocket& peer) {
        is_ok = RecvFile(peer);
        is_done = true;
    }
  private:
    // RecvAll() may receive more.
    static std::string RecvExactly(RawSocket& peer, size_t len) {
        std::string received(len, '\0');
        size_t received_len = 0;
        while (received_len < len) {
            const int part_len = peer.Recv(&received[received_len],
                                           static_cast<int>(len - received_len), 5000);
            if (part_len <= 0) {
                break;
            }
            received_len += part_len;
        }
        received.resize(received_len);
        return received;
    }
    // returns false if something is wrong
    bool RecvFile(RawSocket& peer) {
        SleepMs(100);
        bool is_ended = false;
        for (size_t i = 0; !is_ended || packet_cnt < PACKET_CNT; i++) {
            if (i % 2 == 0) {
                SleepMs(1);
            }
            const std::string header = RecvExactly(peer, 4);
            if (header.length() != 4) {
                return false;
            }
            const size_t value = asock::ParseHeader(header.data());
            const size_t len = value & 0x7FFFFFFF;
            const std::string body = RecvExactly(peer, len);
            if (body.length() != len) {
                return false;
            }
            if (value == len) {
                packet_cnt++;
            } else if (len < 5) {
                return false;
            } else if (body[0] == 1) {
                begin = body;
            } else if (body[0] == 2) {
                data += body.substr(5);
            } else if (body[0] == 3) { // everything was sent : answer that it is saved
                peer.Send(MakeHeader(0x80000006ul) + "\5" + body.substr(1, 4) +
                          std::string(1, '\0'));
                is_ended = true;
            } else {
                return false;
            }
        }
        return true;
    }
};

// Otherwise the system takes so much data that the library never has to wait.
void SetSmallSendBuffer(Context* ctx_ptr) {
    const int size = 100000;
    EXPECT_EQ(setsockopt(ctx_ptr->socket, SOL_SOCKET, SO_SNDBUF, (const char*)&size,
                         sizeof(size)), 0);
}

// Everything arrives, and only a small part of the file is in memory.
TEST_F(FileTransferTest, ServerSendsToSlowPeer) {
    const int port = FreePort();
    const std::string data = MakePattern(1, 30000000);
    const std::string path = Create("large", data);
    FileServer peer;
    peer.server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        SetSmallSendBuffer(ctx_ptr);
        peer.client_id = ctx_ptr->connection_id;
    });
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    RawSocket slow;
    ASSERT_TRUE(slow.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return peer.client_id != 0; }));
    ASSERT_TRUE(peer.server.SendFileById(peer.client_id, path));
    SlowReceiver receiver;
    std::thread thread([&] { receiver.Run(slow); });
    size_t max_size = 0;
    size_t sent_cnt = 0;
    while (!receiver.is_done) {
        size_t size = 0;
        peer.server.GetPendingSendSizeById(peer.client_id, &size);
        max_size = std::max<size_t>(max_size, size);
        if (sent_cnt < SlowReceiver::PACKET_CNT &&
            peer.server.SendDataById(peer.client_id, "packet", 6)) {
            sent_cnt++;
        }
        SleepMs(1);
    }
    thread.join();
    ASSERT_TRUE(receiver.is_ok);
    EXPECT_EQ(receiver.begin.substr(13), path);
    EXPECT_TRUE(receiver.data == data);
    EXPECT_EQ(receiver.packet_cnt, sent_cnt);
    EXPECT_GT(max_size, 0u);
    EXPECT_LT(max_size, 200000u);
    ASSERT_TRUE(peer.log.WaitForCount("sent", 1));
    EXPECT_TRUE(peer.log.Get("sent")[0].is_ok);
}

TEST_F(FileTransferTest, ClientSendsToSlowPeer) {
    const unsigned short port = FreePort();
    const std::string data = MakePattern(2, 30000000);
    const std::string path = Create("large", data);
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    FileClient me;
    me.client.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char*, size_t) {
        SetSmallSendBuffer(ctx_ptr);
        me.recv_cnt++;
        return true;
    });
    ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
    RawSocket slow(listener.Accept());
    slow.Send(MakePacket("go"));
    ASSERT_TRUE(WaitFor([&] { return me.recv_cnt == 1; }));
    ASSERT_TRUE(me.client.SendFileToServer(path));
    SlowReceiver receiver;
    std::thread thread([&] { receiver.Run(slow); });
    size_t max_size = 0;
    size_t sent_cnt = 0;
    while (!receiver.is_done) {
        max_size = std::max<size_t>(max_size, me.client.GetPendingSendSize());
        if (sent_cnt < SlowReceiver::PACKET_CNT && me.client.SendToServer("packet", 6)) {
            sent_cnt++;
        }
        SleepMs(1);
    }
    thread.join();
    ASSERT_TRUE(receiver.is_ok);
    EXPECT_EQ(receiver.begin.substr(13), path);
    EXPECT_TRUE(receiver.data == data);
    EXPECT_EQ(receiver.packet_cnt, sent_cnt);
    EXPECT_GT(max_size, 0u);
    EXPECT_LT(max_size, 200000u);
    ASSERT_TRUE(me.log.WaitForCount("sent", 1));
    EXPECT_TRUE(me.log.Get("sent")[0].is_ok);
}

// The file has to wait at first, and must be sent later.
TEST_F(FileTransferTest, SendFileWhilePacketsAreWaiting) {
    const int port = FreePort();
    const std::string data = MakePattern(3, 1000000);
    const std::string path = Create("a", data);
    FileServer peer;
    peer.server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        SetSmallSendBuffer(ctx_ptr);
        peer.client_id = ctx_ptr->connection_id;
    });
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    RawSocket slow;
    ASSERT_TRUE(slow.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return peer.client_id != 0; }));
    const std::string packet = MakePattern(4, 2000000);
    for (size_t i = 0; i < SlowReceiver::PACKET_CNT; i++) { // windows takes the first one at once
        ASSERT_TRUE(peer.server.SendDataById(peer.client_id, packet.data(),
                                             i < 5 ? packet.length() : 1));
    }
    size_t size = 0;
    ASSERT_TRUE(peer.server.GetPendingSendSizeById(peer.client_id, &size));
    ASSERT_GT(size, 1000000u);
    ASSERT_TRUE(peer.server.SendFileById(peer.client_id, path));
    SlowReceiver receiver;
    receiver.Run(slow);
    ASSERT_TRUE(receiver.is_ok);
    EXPECT_EQ(receiver.begin.substr(13), path);
    EXPECT_TRUE(receiver.data == data);
    ASSERT_TRUE(peer.log.WaitForCount("sent", 1));
    EXPECT_TRUE(peer.log.Get("sent")[0].is_ok);
}

// Needs 9 GB of free disk space, and is not executed by default :
// regressiontest --gtest_also_run_disabled_tests --gtest_filter=*LargerThan4GB
TEST_F(FileTransferTest, DISABLED_LargerThan4GB) {
    const unsigned short port = FreePort();
    const uint64_t size = 4400000123u;
    const uint64_t step = 1000000;
    const std::string path = Path("huge");
    {
        std::ofstream file(path, std::ios::binary);
        for (uint64_t pos = 0; pos < size; pos += step) { // a different content everywhere
            const std::string number = std::to_string(pos);
            file.seekp(static_cast<std::streamoff>(pos));
            file.write(number.data(), static_cast<std::streamsize>(number.length()));
        }
        file.seekp(static_cast<std::streamoff>(size - 1));
        file << "x";
        ASSERT_TRUE(file.good());
    }
    FileServer peer;
    FileClient me;
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
    ASSERT_TRUE(me.client.SendFileToServer(path));
    ASSERT_TRUE(me.log.WaitForCount("sent", 1, 600000));
    ASSERT_TRUE(me.log.Get("sent")[0].is_ok);
    EXPECT_EQ(me.log.Get("sent")[0].file.size, size);
    ASSERT_TRUE(peer.log.WaitForCount("received", 1));
    EXPECT_EQ(peer.log.Get("received")[0].file.size, size);
    std::ifstream sent(path, std::ios::binary);
    std::ifstream received(Received(path), std::ios::binary);
    std::vector<char> sent_part(step);
    std::vector<char> received_part(step);
    uint64_t compared = 0;
    while (true) {
        sent.read(sent_part.data(), static_cast<std::streamsize>(step));
        received.read(received_part.data(), static_cast<std::streamsize>(step));
        ASSERT_EQ(sent.gcount(), received.gcount()) << compared;
        if (sent.gcount() == 0) {
            break;
        }
        ASSERT_TRUE(sent_part == received_part) << compared;
        compared += static_cast<uint64_t>(sent.gcount());
    }
    EXPECT_EQ(compared, size);
}

// Packets and OnSendReady() work while a file is sent, even with a tiny limit.
TEST_F(FileTransferTest, PacketsAreNotStarved) {
    const unsigned short port = FreePort();
    FileServer peer;
    FileClient me;
    std::atomic<size_t> ready_cnt{0};
    peer.server.SetMaxPendingSendSize(1000);
    peer.server.SetCbOnSendReady([&](Context*) { ready_cnt++; });
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
    ASSERT_TRUE(WaitFor([&] { return peer.client_id != 0; }));
    const std::string path = Create("large", MakePattern(1, 50000000));
    ASSERT_TRUE(peer.server.SendFileById(peer.client_id, path));
    size_t sent_cnt = 0;
    while (peer.log.Get("sent").empty() && sent_cnt < 100000) {
        const size_t former_ready_cnt = ready_cnt;
        if (peer.server.SendDataById(peer.client_id, "packet", 6)) {
            sent_cnt++;
        } else {
            ASSERT_TRUE(WaitFor([&] { return ready_cnt > former_ready_cnt; }));
        }
    }
    ASSERT_TRUE(peer.log.WaitForCount("sent", 1));
    EXPECT_TRUE(peer.log.Get("sent")[0].is_ok);
    EXPECT_TRUE(WaitFor([&] { return me.recv_cnt == sent_cnt; }));
    EXPECT_TRUE(Load(Received(path)) == Load(path));
}

TEST_F(FileTransferTest, SendFileFails) {
    const unsigned short port = FreePort();
    const std::string path = Create("a", "a");
    FileServer peer;
    FileClient me;
    EXPECT_FALSE(me.client.SendFileToServer(path)); // not connected
    EXPECT_FALSE(peer.server.SendFileById(1, path));
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
    ASSERT_TRUE(WaitFor([&] { return peer.client_id != 0; }));
    EXPECT_FALSE(peer.server.SendFileById(peer.client_id + 1000, path));
    EXPECT_FALSE(me.client.SendFileToServer(Path("missing")));
    EXPECT_NE(me.client.GetLastErrMsg().find("missing"), std::string::npos);
    EXPECT_FALSE(me.client.SetCbOnFileSent(nullptr));
    ASSERT_TRUE(me.client.SendFileToServer(path));
    ASSERT_TRUE(me.log.WaitForCount("sent", 1));
    EXPECT_EQ(me.log.Get("sent")[0].file.id, 1u); // the failed calls are not counted
    Received(path);

    ASockUdpClient udp_client;
    ASSERT_TRUE(udp_client.InitUdpClient(LOCAL_IP, FreePort(SOCK_DGRAM), 1024));
    EXPECT_FALSE(udp_client.SendFileToServer(path));
}

// Frames that the library never sends
TEST_F(FileTransferTest, InvalidFrames) {
    const int port = FreePort();
    FileServer peer;
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    const std::string name = Path("raw");
    const std::string saved = Received(name);
    const std::string id("\0\0\0\1", 4);
    const auto frame = [](const std::string& body) {
        return MakeHeader(0x80000000ul + static_cast<unsigned long>(body.size())) + body;
    };
    const std::string begin = frame("\1" + id + std::string("\0\0\0\0\0\0\0\2", 8) + name);
    const std::vector<std::string> invalid = {
        frame("\2" + id + "x"),                             // data without a file
        frame("\3" + id),
        frame("\5" + id + std::string(1, '\0')),            // the result of an unknown file
        frame("\7" + id),                                   // unknown type
        frame(""),
        MakeHeader(0xFFFFFFFFul),                           // too long
        MakeHeader(0x80000000ul + 65536 + 6),
        begin + begin,                                      // two files at once
        begin + frame("\2" + id + "xyz"),                   // larger than announced
        begin + frame("\2" + id + "x") + frame("\3" + id),  // smaller than announced
        begin + frame(std::string("\2\0\0\0\2x", 6)),       // other id
        frame("\1" + id + std::string("\0\0\0\0\0\0\0\2", 8) + "../" + name),
    };
    for (size_t i = 0; i < invalid.size(); i++) {
        RawSocket raw;
        ASSERT_TRUE(raw.Connect(port));
        raw.Send(invalid[i]);
        EXPECT_TRUE(raw.IsClosedByPeer(5000)) << i;
        EXPECT_TRUE(peer.log.WaitForCount("disconnected", i + 1)) << i;
    }
    for (const FileLog::Entry& entry : peer.log.Get("received")) {
        EXPECT_FALSE(entry.is_ok);
    }
    EXPECT_FALSE(FileExists(saved));
    EXPECT_EQ(CountParts(saved), 0);
    // The same file, sent correctly
    RawSocket raw;
    ASSERT_TRUE(raw.Connect(port));
    raw.Send(begin + frame("\2" + id + "x") + frame("\2" + id + "y") + frame("\3" + id));
    char answer[10];
    ASSERT_EQ(raw.Recv(answer, sizeof(answer), 5000), 10);
    EXPECT_EQ(std::string(answer, 10), frame("\5" + id + std::string(1, '\0')));
    EXPECT_EQ(Load(saved), "xy");
}

// A packet that is larger than the limit is waiting : the answer must still be possible.
TEST_F(FileTransferTest, LargePacketIsWaiting) {
    const int port = FreePort();
    const std::string data = MakePattern(1, 10000000);
    std::atomic<size_t> pending_size{0};
    FileServer peer;
    peer.server.SetMaxPendingSendSize(100000);
    peer.server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        size_t size = 0;
        for (int i = 0; i < 100 && size == 0; i++) { // the first ones fill the socket buffer
            peer.server.SendData(ctx_ptr, data.data(), data.length());
            peer.server.GetPendingSendSizeById(ctx_ptr->connection_id, &size);
        }
        pending_size = size;
    });
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    RawSocket raw;
    ASSERT_TRUE(raw.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return pending_size > 2000000; }));
    const std::string name = Path("raw");
    const std::string saved = Received(name);
    const std::string id("\0\0\0\1", 4);
    const std::string begin = "\1" + id + std::string("\0\0\0\0\0\0\0\1", 8) + name;
    raw.Send(MakeHeader(0x80000000ul + static_cast<unsigned long>(begin.size())) + begin +
             MakeHeader(0x80000006ul) + "\2" + id + "x" + MakeHeader(0x80000005ul) + "\3" + id +
             MakePacket("hi"));
    EXPECT_TRUE(WaitFor([&] { return peer.recv_cnt == 1; }));
    ASSERT_EQ(peer.log.Get("received").size(), 1u);
    EXPECT_TRUE(peer.log.Get("received")[0].is_ok);
    EXPECT_EQ(Load(saved), "x");
    EXPECT_TRUE(peer.log.Get("disconnected").empty()) << peer.server.GetLastErrMsg();
}

// OnFileSent() may delete the file, also if only a part of it was sent.
TEST_F(FileTransferTest, DeleteInCallback) {
    const unsigned short port = FreePort();
    std::atomic<int> deleted_cnt{0};
    FileServer peer("");
    FileClient me;
    me.client.SetCbOnFileSent([&](Context*, const asock::FileInfo& file, bool is_ok) {
        deleted_cnt += std::remove(file.path.c_str()) == 0 ? 1 : 0;
        me.log.Add("sent", file, is_ok);
    });
    ASSERT_TRUE(peer.server.RunTcpServer(LOCAL_IP, port));
    ASSERT_TRUE(me.client.InitTcpClient(LOCAL_IP, port));
    const std::string path = Create("large", MakePattern(1, 30000000));
    ASSERT_TRUE(me.client.SendFileToServer(path));
    ASSERT_TRUE(me.log.WaitForCount("sent", 1));
    EXPECT_EQ(deleted_cnt, 1);
    EXPECT_FALSE(FileExists(path));
}

// A peer that offers files, but never receives the answers, must not use up the memory.
TEST_F(FileTransferTest, AnswersAreLimited) {
    const int port = FreePort();
    TcpEchoServer echo;
    echo.server.SetMaxPendingSendSize(1);
    std::atomic<bool> is_closed{false};
    echo.server.SetCbOnClientDisconnected([&](Context*) { is_closed = true; });
    ASSERT_TRUE(echo.Run(port));
    RawSocket raw;
    ASSERT_TRUE(raw.Connect(port));
    const std::string body = std::string("\1\0\0\0\1", 5) + std::string(8, '\0') + "a";
    std::string frames;
    for (int i = 0; i < 1000; i++) {
        frames += MakeHeader(0x80000000ul + static_cast<unsigned long>(body.size())) + body;
    }
    const auto start = std::chrono::steady_clock::now();
    while (!is_closed && std::chrono::steady_clock::now() - start < std::chrono::seconds(30)) {
        raw.Send(frames);
    }
    EXPECT_TRUE(is_closed);
    EXPECT_NE(echo.server.GetLastErrMsg(), "");
    echo.server.StopServer(); // it uses the default callbacks
}

// Many clients and server threads, every thread adds files.
TEST_F(FileTransferTest, ManyClients) {
    const unsigned short port = FreePort();
    const int client_cnt = 10;
    const size_t file_cnt = 20;
    const std::string path = Create("many", MakePattern(3, 200000));
    std::atomic<size_t> ok_cnt{0};
    std::atomic<size_t> failed_cnt{0};
    std::mutex lock;
    std::vector<uint64_t> ids;
    std::vector<std::unique_ptr<ASockTcpClient>> clients;
    ASockTcpServer server;
    const auto count = [&](Context*, const asock::FileInfo&, bool is_ok) {
        (is_ok ? ok_cnt : failed_cnt)++;
    };
    server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        std::lock_guard<std::mutex> guard(lock);
        ids.push_back(ctx_ptr->connection_id);
    });
    server.SetCbOnFileSent(count);
    server.SetCbOnFileOffered([&](Context* ctx_ptr, const asock::FileInfo& file) {
        std::lock_guard<std::mutex> guard(lock);
        paths_.push_back("to." + std::to_string(ctx_ptr->connection_id) + "." + file.name);
        return paths_.back();
    });
    server.SetCbOnFileReceived([&](Context* ctx_ptr, const asock::FileInfo& file, bool is_ok) {
        EXPECT_TRUE(is_ok) << server.GetLastErrMsg();
        count(ctx_ptr, file, is_ok);
    });
    ASSERT_TRUE(server.SetServerThreadCount(4));
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    for (int i = 0; i < client_cnt; i++) {
        clients.emplace_back(new ASockTcpClient);
        clients[i]->SetCbOnFileSent(count);
        clients[i]->SetCbOnFileOffered([&, i](Context*, const asock::FileInfo& file) {
            std::lock_guard<std::mutex> guard(lock);
            paths_.push_back("to.c" + std::to_string(i) + "." + file.name);
            return paths_.back();
        });
        ASockTcpClient* client = clients[i].get();
        client->SetCbOnFileReceived([&, client](Context* ctx_ptr, const asock::FileInfo& file,
                                                bool is_ok) {
            EXPECT_TRUE(is_ok) << client->GetLastErrMsg();
            count(ctx_ptr, file, is_ok);
        });
        ASSERT_TRUE(clients[i]->InitTcpClient(LOCAL_IP, port));
    }
    ASSERT_TRUE(WaitFor([&] {
        std::lock_guard<std::mutex> guard(lock);
        return ids.size() == static_cast<size_t>(client_cnt);
    }));
    const std::vector<uint64_t> all_ids = ids;
    std::thread server_side([&] {
        for (size_t i = 0; i < file_cnt; i++) {
            for (uint64_t id : all_ids) {
                EXPECT_TRUE(server.SendFileById(id, path)) << server.GetLastErrMsg();
            }
        }
    });
    for (size_t i = 0; i < file_cnt; i++) {
        for (auto& client : clients) {
            EXPECT_TRUE(client->SendFileToServer(path)) << client->GetLastErrMsg();
        }
    }
    server_side.join();
    // both directions, and both sides report
    EXPECT_TRUE(WaitFor([&] { return ok_cnt + failed_cnt == client_cnt * file_cnt * 4; }, 60000));
    EXPECT_EQ(failed_cnt, 0u);
    clients.clear();
    server.StopServer();
    for (const std::string& saved : std::set<std::string>(paths_.begin(), paths_.end())) {
        EXPECT_TRUE(Load(saved) == Load(path)) << saved;
    }
}

// The data of the callback stays valid until the callback returns.
TEST_F(RegressionTest, DataIsValidAfterDisconnectInCallback) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    const std::string expected = MakePattern(1, 1000);
    std::atomic<int> recv_cnt{0};
    std::atomic<bool> is_same{false};
    ASockTcpClient client;
    client.SetCbOnRecvedCompletePacket([&](Context*, const char* data, size_t len) {
        client.Disconnect();
        SleepMs(100); // more data arrives meanwhile
        is_same = (std::string(data, len) == expected);
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    peer.Send(MakePacket(expected));
    SleepMs(50);
    peer.Send(MakePacket(MakePattern(2, 1000)));
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 1; }));
    EXPECT_TRUE(is_same);
    client.Disconnect();
    EXPECT_EQ(recv_cnt, 1);
}

////////////////////////////////////////////////////////////////////////////////
// one platform only
////////////////////////////////////////////////////////////////////////////////
#ifdef _WIN32

// No fixture : nobody but the library may call WSAStartup here.
TEST(RegressionWindowsTest, StartupAndCleanupArePaired) {
    ASSERT_TRUE(StartNetwork()); // FreePort() needs winsock
    const int port = FreePort();
    StopNetwork();
    {
        TcpEchoServer echo;
        ASSERT_TRUE(echo.Run(port));
        ASockTcpClient never_connected;
        ASockTcpClient client;
        for (int i = 0; i < 3; i++) {
            EXPECT_TRUE(client.InitTcpClient(LOCAL_IP, static_cast<unsigned short>(port)));
            client.Disconnect();
        }
        echo.server.StopServer();
    }
    SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_EQ(sock, INVALID_SOCKET);
    EXPECT_EQ(WSAGetLastError(), WSANOTINITIALISED);
    if (sock != INVALID_SOCKET) {
        closesocket(sock);
    }
}

#else

// A signal interrupts the event waiting of the server thread (EINTR).
TEST_F(RegressionTest, SignalWhileRunning) {
    struct sigaction action;
    struct sigaction old_action;
    memset(&action, 0x00, sizeof(action));
    action.sa_handler = [](int) {};
    sigaction(SIGUSR1, &action, &old_action);
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.Run(port));
    // Blocked in this thread only : the server thread gets the signal.
    sigset_t signals;
    sigset_t old_signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &signals, &old_signals);
    for (int i = 0; i < 3; i++) {
        SleepMs(50);
        kill(getpid(), SIGUSR1);
    }
    SleepMs(100);
    EXPECT_TRUE(echo.server.IsServerRunning());
    EXPECT_TRUE(IsServing(port));
    echo.server.StopServer();
    pthread_sigmask(SIG_SETMASK, &old_signals, NULL);
    sigaction(SIGUSR1, &old_action, NULL);
}

// accept() fails with EMFILE : the server must survive and serve again later.
TEST_F(RegressionTest, OutOfFileDescriptors) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.Run(port));
    // Created before the limit is lowered
    std::vector<Socket> peers;
    int max_fd = 0;
    for (int i = 0; i < 30; i++) {
        peers.push_back(socket(AF_INET, SOCK_STREAM, 0));
        max_fd = std::max(max_fd, peers.back());
    }
    struct rlimit old_limit;
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &old_limit), 0);
    struct rlimit limit = old_limit;
    limit.rlim_cur = static_cast<rlim_t>(max_fd) + 5;
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &limit), 0);
    const sockaddr_in addr = LocalAddr(port);
    for (Socket peer : peers) {
        EXPECT_EQ(connect(peer, (const sockaddr*)&addr, sizeof(addr)), 0);
    }
    SleepMs(300);
    EXPECT_LT(echo.server.GetCountOfClients(), 30); // the limit was really reached
    EXPECT_TRUE(echo.server.IsServerRunning());
    for (Socket peer : peers) {
        CloseSocket(peer);
    }
    setrlimit(RLIMIT_NOFILE, &old_limit);
    EXPECT_TRUE(IsServing(port));
    echo.server.StopServer();
}

// Sending to a closed connection must return an error, not kill the process.
class SigPipeTest : public RegressionTest {
  protected:
    void SetUp() override {
        RegressionTest::SetUp();
        old_handler_ = signal(SIGPIPE, SIG_DFL);
    }
    void TearDown() override {
        signal(SIGPIPE, old_handler_);
        RegressionTest::TearDown();
    }
  private:
    void (*old_handler_)(int) = SIG_DFL;
};

TEST_F(SigPipeTest, ClientSendsToClosedConnection) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    std::atomic<int> recv_cnt{0};
    ASockTcpClient client;
    client.SetCbOnRecvedCompletePacket([&](Context*, const char*, size_t) {
        recv_cnt++;
        SleepMs(400); // the client thread does not notice the disconnection meanwhile
        return true;
    });
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    peer.Send(MakePacket("a"));
    ASSERT_TRUE(WaitFor([&] { return recv_cnt == 1; }));
    peer.Close();
    bool is_failed = false;
    for (int i = 0; i < 10; i++) {
        is_failed = !client.SendToServer("x", 1) || is_failed;
        SleepMs(10);
    }
    EXPECT_TRUE(is_failed);
    client.Disconnect();
}

TEST_F(SigPipeTest, ServerSendsToClosedConnection) {
    const int port = FreePort();
    std::atomic<bool> is_failed{false};
    std::atomic<bool> is_done{false};
    ASockTcpServer server;
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        for (int i = 0; i < 10; i++) {
            SleepMs(10); // the peer is closed meanwhile
            if (!server.SendData(ctx_ptr, data, len)) {
                is_failed = true;
            }
        }
        is_done = true;
        return true;
    });
    ASSERT_TRUE(server.RunTcpServer(LOCAL_IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(MakePacket("a"));
    peer.Close();
    EXPECT_TRUE(WaitFor([&] { return is_done.load(); }));
    EXPECT_TRUE(is_failed);
    EXPECT_TRUE(server.IsServerRunning());
    server.StopServer();
}

// The number of a closed socket is reused by the next file. Disconnect() must not
// close it again.
TEST_F(RegressionTest, DisconnectKeepsOtherFiles) {
    const unsigned short port = FreePort();
    RawSocket listener;
    ASSERT_TRUE(listener.Listen(port));
    ASockTcpClient client;
    ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port));
    RawSocket peer(listener.Accept());
    peer.Close();
    ASSERT_TRUE(WaitFor([&] { return !client.IsConnected(); }));
    SleepMs(50);
    std::vector<int> files;
    for (int i = 0; i < 8; i++) {
        files.push_back(open("/dev/null", O_RDWR));
    }
    client.Disconnect();
    for (int file : files) {
        EXPECT_NE(fcntl(file, F_GETFD), -1);
        close(file);
    }
}

#endif

} // namespace
