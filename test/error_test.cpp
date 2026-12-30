// Tests of SetCbOnError() and OnError(). Everything uses the loopback address.
// TLS is tested in tls_test.cpp.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#define ASOCK_CHECK_SENDDATA 1 // check it in release builds too
#include "asock/asock_ipc_client.hpp"
#include "asock/asock_ipc_server.hpp"
#include "asock/asock_tcp_client.hpp"
#include "asock/asock_tcp_server.hpp"
#include "asock/asock_udp_client.hpp"
#include "asock/asock_udp_server.hpp"
#include "asock/asock_websocket_server.hpp"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <fcntl.h>
#include <sys/resource.h>
#endif

namespace {

using asock::Context;
using asock::EnumErrorLevel;
using asock::ErrorInfo;
using Clock = std::chrono::steady_clock;

const char* const IP = "127.0.0.1";
const EnumErrorLevel LEVEL_ERROR = EnumErrorLevel::LEVEL_ERROR;
const EnumErrorLevel LEVEL_WARNING = EnumErrorLevel::LEVEL_WARNING;
const std::string INVALID_HEADER = "\x7F\xFF\xFF\xFF"; // the packet would be too large
const std::string INVALID_FILE_FRAME = "\xFF\xFF\xFF\xFF";

////////////////////////////////////////////////////////////////////////////////
void SleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool WaitFor(const std::function<bool()>& condition, int timeout_ms = 10000) {
    const Clock::time_point end = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (Clock::now() < end) {
        if (condition()) {
            return true;
        }
        SleepMs(2);
    }
    return condition();
}

std::string MakePacket(const std::string& data) {
    asock::ST_HEADER header;
    asock::BuildHeader(&header, data.length());
    return std::string(header.data_len, asock::ASOCK_HEADER_SIZE) + data;
}

////////////////////////////////////////////////////////////////////////////////
// A socket without asock
class RawSocket {
  public:
    explicit RawSocket(int type = SOCK_STREAM, const std::string& ip = IP) : ip_(ip) {
        sock_ = socket(ip.find(':') == std::string::npos ? AF_INET : AF_INET6, type, 0);
#ifdef SO_NOSIGPIPE
        int on = 1;
        setsockopt(sock_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    }
    ~RawSocket() { Close(); }
    RawSocket(const RawSocket&) = delete;
    RawSocket& operator=(const RawSocket&) = delete;

    bool Bind(int port) {
        asock::SocketAddress address;
        return asock::ParseIp(ip_, port, &address) &&
               bind(sock_, (const asock::SOCKADDR*)&address, address.GetLen()) == 0;
    }
    asock::SOCKET_T Get() const { return sock_; }
    bool Listen() { return listen(sock_, 5) == 0; }
    asock::SOCKET_T Accept() { return accept(sock_, nullptr, nullptr); }
    bool Connect(int port) {
        asock::SocketAddress address;
        return asock::ParseIp(ip_, port, &address) &&
               connect(sock_, (const asock::SOCKADDR*)&address, address.GetLen()) == 0;
    }
    int GetPort() {
        asock::SocketAddress address;
        socklen_t len = sizeof(address);
        getsockname(sock_, (asock::SOCKADDR*)&address, &len);
        return ntohs(ip_.find(':') == std::string::npos ? address.v4.sin_port :
                                                          address.v6.sin6_port);
    }
    // as ErrorInfo::client_address
    std::string GetAddress() { return std::string(IP) + ":" + std::to_string(GetPort()); }
    void Send(const std::string& data) { Send(sock_, data); }
    static void Send(asock::SOCKET_T sock, const std::string& data) {
#ifdef MSG_NOSIGNAL
        const auto result = send(sock, data.data(), data.length(), MSG_NOSIGNAL);
#else
        const auto result = send(sock, data.data(), static_cast<int>(data.length()), 0);
#endif
        (void)result;
    }
    // returns what has arrived until the peer closes the connection
    std::string RecvAll() {
        std::string data;
        char buffer[1024];
        for (;;) {
            const auto len = recv(sock_, buffer, sizeof(buffer), 0);
            if (len <= 0) {
                return data;
            }
            data.append(buffer, static_cast<size_t>(len));
        }
    }
    std::string Recv() {
        char buffer[1024];
        const auto len = recv(sock_, buffer, sizeof(buffer), 0);
        return len > 0 ? std::string(buffer, static_cast<size_t>(len)) : std::string();
    }
    void Close() {
        if (sock_ != NO_SOCKET) {
            Close(sock_);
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
    static void Close(asock::SOCKET_T sock) {
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
    }

  private:
    static const asock::SOCKET_T NO_SOCKET = static_cast<asock::SOCKET_T>(-1);
    std::string     ip_;
    asock::SOCKET_T sock_;
};

// A port that nobody uses
int FreePort(int type = SOCK_STREAM, const std::string& ip = IP) {
    RawSocket sock(type, ip);
    EXPECT_TRUE(sock.Bind(0));
    return sock.GetPort();
}

////////////////////////////////////////////////////////////////////////////////
// Keeps the errors, and what else has happened, in this order.
class ErrorLog {
  public:
    template <typename T>
    void Attach(T& server_or_client) {
        EXPECT_TRUE(server_or_client.SetCbOnError([this](const ErrorInfo& error) { Add(error); }));
    }
    void Add(const ErrorInfo& error) {
        std::lock_guard<std::mutex> guard(lock_);
        errors_.push_back(error);
        events_.push_back("error");
    }
    void AddEvent(const std::string& event) {
        std::lock_guard<std::mutex> guard(lock_);
        events_.push_back(event);
    }
    size_t GetCount() {
        std::lock_guard<std::mutex> guard(lock_);
        return errors_.size();
    }
    std::vector<ErrorInfo> Get() {
        std::lock_guard<std::mutex> guard(lock_);
        return errors_;
    }
    ErrorInfo GetLast() {
        std::lock_guard<std::mutex> guard(lock_);
        return errors_.empty() ? ErrorInfo() : errors_.back();
    }
    std::vector<std::string> GetEvents() {
        std::lock_guard<std::mutex> guard(lock_);
        return events_;
    }
    bool Wait(size_t cnt) {
        return WaitFor([&] { return GetCount() >= cnt; });
    }

  private:
    std::mutex               lock_;
    std::vector<ErrorInfo>   errors_;
    std::vector<std::string> events_;
};

bool Contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

// Echoes every packet.
template <typename ServerT>
struct EchoServer {
    // The server must be the last member : it is destroyed first.
    ErrorLog              log;
    std::atomic<int>      connected_cnt{0};
    std::atomic<int>      disconnected_cnt{0};
    std::atomic<uint64_t> last_id{0};
    ServerT               server;

    EchoServer() {
        log.Attach(server);
        server.SetCbOnClientConnected([this](Context* ctx_ptr) {
            last_id = ctx_ptr->connection_id;
            connected_cnt++;
        });
        server.SetCbOnClientDisconnected([this](Context*) {
            log.AddEvent("disconnected");
            disconnected_cnt++;
        });
        server.SetCbOnRecvedCompletePacket([this](Context* ctx_ptr, const char* data, size_t len) {
            return server.SendData(ctx_ptr, data, len);
        });
    }
    ~EchoServer() { server.StopServer(); }
};
using TcpEchoServer = EchoServer<asock::ASockTcpServer>;

////////////////////////////////////////////////////////////////////////////////
class ErrorTest : public ::testing::Test {
  protected:
#ifdef _WIN32
    void SetUp() override {
        WSADATA wsa_data;
        ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa_data), 0);
    }
    void TearDown() override { WSACleanup(); }
#endif
};

////////////////////////////////////////////////////////////////////////////////
// The messages of a thread
////////////////////////////////////////////////////////////////////////////////
TEST_F(ErrorTest, RecorderGetsTheMessagesOfItsThreadOnly) {
    asock::LastErrMsg last_msg;
    asock::ErrMsgRecorder recorder;
    EXPECT_EQ(recorder.GetMsg(), "");
    last_msg = "first";
    std::thread([&] {
        last_msg = "other thread";
        asock::ErrMsgRecorder other;
        last_msg = "other thread again";
        EXPECT_EQ(other.GetMsg(), "other thread again");
    }).join();
    EXPECT_EQ(recorder.GetMsg(), "first");
    EXPECT_EQ(static_cast<std::string>(last_msg), "other thread again");
    {
        asock::ErrMsgRecorder inner;
        EXPECT_EQ(inner.GetMsg(), "");
        last_msg = "inner";
        EXPECT_EQ(inner.GetMsg(), "inner");
    }
    EXPECT_EQ(recorder.GetMsg(), "first");
    last_msg = "last";
    EXPECT_EQ(recorder.GetMsg(), "last");
}

// The later ones are only consequences of the first one.
TEST_F(ErrorTest, FirstReasonCounts) {
    class Tester : public asock::ASockErrorBase {
      public:
        std::vector<std::string> msgs;
        void Test() {
            Context ctx;
            ReportCloseReason(&ctx); // there is no reason
            SetCloseReason(&ctx, ASOCK_WHERE, "first");
            SetCloseReason(&ctx, ASOCK_WHERE, "second");
            ReportCloseReason(&ctx);
            ReportCloseReason(&ctx); // it was told already
            SetCloseReason(&ctx, ASOCK_WHERE, "dropped");
            TakeCloseReason(&ctx);
            ReportCloseReason(&ctx);
            SetCloseReason(&ctx, ASOCK_WHERE, "next connection");
            ReportCloseReason(&ctx);
        }

      private:
        bool IsServer() const override { return false; }
        void OnError(const ErrorInfo& error) override { msgs.push_back(error.msg); }
    };
    Tester tester;
    tester.Test();
    EXPECT_EQ(tester.msgs, (std::vector<std::string>{"first", "next connection"}));
}

TEST_F(ErrorTest, WhereHasNoFolder) {
    EXPECT_EQ(asock::GetWhere("C:\\dev\\asock\\a.hpp", "Run", 7), "a.hpp:Run:7");
    EXPECT_EQ(asock::GetWhere("/usr/include/asock/a.hpp", "Run", 7), "a.hpp:Run:7");
    EXPECT_EQ(asock::GetWhere("a.hpp", "Run", 7), "a.hpp:Run:7");
}

TEST_F(ErrorTest, RefusesNoCallback) {
    asock::ASockTcpServer server;
    EXPECT_FALSE(server.SetCbOnError(nullptr));
    EXPECT_EQ(server.GetLastErrMsg(), "callback is null");
    asock::ASockUdpClient client;
    EXPECT_FALSE(client.SetCbOnError(nullptr));
    EXPECT_EQ(client.GetLastErrMsg(), "callback is null");
}

////////////////////////////////////////////////////////////////////////////////
// The server closes a connection
////////////////////////////////////////////////////////////////////////////////
TEST_F(ErrorTest, InvalidPacketTellsWhichClient) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.RunTcpServer(IP, port));
    RawSocket good_peer;
    ASSERT_TRUE(good_peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == 1; }));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == 2; }));
    const std::string address = peer.GetAddress();
    peer.Send(INVALID_HEADER);
    ASSERT_TRUE(WaitFor([&] { return echo.disconnected_cnt == 1; }));

    ASSERT_EQ(echo.log.GetCount(), 1u);
    const ErrorInfo error = echo.log.GetLast();
    EXPECT_EQ(error.level, LEVEL_WARNING);
    EXPECT_EQ(error.msg, "invalid packet header received");
    EXPECT_EQ(error.connection_id, echo.last_id);
    EXPECT_EQ(error.client_address, address);
    EXPECT_EQ(error.where.find("asock_"), 0u) << error.where;
    EXPECT_EQ(std::count(error.where.begin(), error.where.end(), ':'), 2) << error.where;
    EXPECT_EQ(echo.log.GetEvents(), (std::vector<std::string>{"error", "disconnected"}));

    good_peer.Send(MakePacket("still working"));
    EXPECT_EQ(good_peer.Recv(), MakePacket("still working"));
    EXPECT_EQ(echo.log.GetCount(), 1u);
}

TEST_F(ErrorTest, AddressOfIpv6Client) {
    {
        RawSocket probe(SOCK_STREAM, "::1");
        if (!probe.Bind(0)) {
            GTEST_SKIP() << "no ipv6";
        }
    }
    const int port = FreePort(SOCK_STREAM, "::1");
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.RunTcpServer("::1", port));
    RawSocket peer(SOCK_STREAM, "::1");
    ASSERT_TRUE(peer.Connect(port));
    peer.Send(INVALID_HEADER);
    ASSERT_TRUE(echo.log.Wait(1));
    EXPECT_EQ(echo.log.GetLast().client_address, "[::1]:" + std::to_string(peer.GetPort()));
}

TEST_F(ErrorTest, IpcClientHasNoAddress) {
    const std::string path = "error_" + std::to_string(getpid()) + ".sock";
    std::remove(path.c_str());
    EchoServer<asock::ASockIpcServer> echo;
    ASSERT_TRUE(echo.server.RunIpcServer(path.c_str())) << echo.server.GetLastErrMsg();
    asock::ASockIpcClient client;
    client.SetRawMode(true); // sends the invalid header
    ASSERT_TRUE(client.InitIpcClient(path.c_str())) << client.GetLastErrMsg();
    ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == 1; }));
    ASSERT_TRUE(client.SendToServer(INVALID_HEADER.data(), INVALID_HEADER.length()));
    ASSERT_TRUE(echo.log.Wait(1));
    const ErrorInfo error = echo.log.GetLast();
    EXPECT_EQ(error.msg, "invalid packet header received");
    EXPECT_EQ(error.connection_id, echo.last_id);
    EXPECT_EQ(error.client_address, "");
    client.Disconnect();
}

// Many threads set the last error message at the same time.
TEST_F(ErrorTest, EveryClientHasItsOwnReason) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.SetServerThreadCount(4));
    ASSERT_TRUE(echo.server.RunTcpServer(IP, port));
    const size_t peer_cnt = 60;
    std::map<std::string, std::string> expected; // address, message
    std::vector<std::unique_ptr<RawSocket>> peers;
    for (size_t i = 0; i < peer_cnt; i++) {
        peers.emplace_back(new RawSocket());
        ASSERT_TRUE(peers.back()->Connect(port));
        expected[peers.back()->GetAddress()] = i % 2 == 0 ? "invalid packet header received" :
                                                            "invalid file frame received";
    }
    ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == static_cast<int>(peer_cnt); }));
    for (size_t i = 0; i < peer_cnt; i++) {
        peers[i]->Send(i % 2 == 0 ? INVALID_HEADER : INVALID_FILE_FRAME);
    }
    ASSERT_TRUE(WaitFor([&] { return echo.disconnected_cnt == static_cast<int>(peer_cnt); }));
    std::map<std::string, std::string> reported;
    std::set<uint64_t> ids;
    for (const ErrorInfo& error : echo.log.Get()) {
        reported[error.client_address] = error.msg;
        ids.insert(error.connection_id);
    }
    EXPECT_EQ(echo.log.GetCount(), peer_cnt);
    EXPECT_EQ(ids.size(), peer_cnt);
    EXPECT_EQ(reported, expected);
}

// The contexts are used again : the reason of a former client must not be reported.
TEST_F(ErrorTest, NormalEndIsNotReported) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.RunTcpServer(IP, port));
    for (int round = 0; round < 3; round++) {
        const size_t old_cnt = echo.log.GetCount();
        RawSocket bad_peer;
        ASSERT_TRUE(bad_peer.Connect(port));
        bad_peer.Send(INVALID_HEADER);
        ASSERT_TRUE(echo.log.Wait(old_cnt + 1));

        for (int how = 0; how < 5; how++) {
            const int connected_cnt = echo.connected_cnt;
            RawSocket peer;
            ASSERT_TRUE(peer.Connect(port));
            ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == connected_cnt + 1; }));
            const uint64_t id = echo.last_id;
            peer.Send(MakePacket("hello"));
            ASSERT_EQ(peer.Recv(), MakePacket("hello"));
            if (how == 0) {
                peer.Close();
            } else if (how == 1) {
                peer.CloseHard();
            } else if (how == 2) {
                EXPECT_TRUE(echo.server.DisconnectById(id));
            } else if (how == 3) {
                EXPECT_TRUE(echo.server.DisconnectAfterSendById(id));
                EXPECT_EQ(peer.RecvAll(), "");
                peer.Close();
            } else {
                peer.Send(MakePacket("half").substr(0, 6)); // an incomplete packet
                peer.Close();
            }
            ASSERT_TRUE(WaitFor([&] { return echo.disconnected_cnt == connected_cnt + 1; })) << how;
        }
        EXPECT_EQ(echo.log.GetCount(), old_cnt + 1);
    }
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return echo.server.GetCountOfClients() == 1; }));
    const size_t old_cnt = echo.log.GetCount();
    echo.server.StopServer();
    EXPECT_EQ(echo.log.GetCount(), old_cnt);
}

// Clients disappear while the server is sending to them.
TEST_F(ErrorTest, ClosedWhileSendingIsNotReported) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.RunTcpServer(IP, port, 64 * 1024));
    const std::string data(100000, 'x');
    for (int i = 0; i < 20; i++) {
        const int connected_cnt = echo.connected_cnt;
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == connected_cnt + 1; }));
        const uint64_t id = echo.last_id;
        for (int packet = 0; packet < 50; packet++) {
            echo.server.SendDataById(id, data.data(), data.length());
        }
        if (i % 2 == 0) {
            peer.CloseHard();
        } else {
            peer.Close();
        }
        while (echo.server.SendDataById(id, data.data(), data.length())) {
            SleepMs(1);
        }
        ASSERT_TRUE(WaitFor([&] { return echo.disconnected_cnt == connected_cnt + 1; }));
    }
    EXPECT_EQ(echo.log.GetCount(), 0u) << echo.log.GetLast().msg;
}

////////////////////////////////////////////////////////////////////////////////
// Wrong usage
////////////////////////////////////////////////////////////////////////////////
TEST_F(ErrorTest, RawModeErrors) {
    const int port = FreePort();
    TcpEchoServer echo;
    echo.server.SetRawMode(true);
    echo.server.SetCbOnRecvedRawData([](Context*, const char*, size_t len) { return len + 1; });
    ASSERT_TRUE(echo.server.RunTcpServer(IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    peer.Send("x");
    ASSERT_TRUE(WaitFor([&] { return echo.disconnected_cnt == 1; }));
    ASSERT_EQ(echo.log.GetCount(), 1u);
    EXPECT_EQ(echo.log.GetLast().level, LEVEL_ERROR);
    EXPECT_EQ(echo.log.GetLast().msg,
              "raw mode error [the callback has returned more than it was given]");
    EXPECT_EQ(echo.log.GetLast().client_address, peer.GetAddress());
    echo.server.StopServer();

    ASSERT_TRUE(echo.server.SetPacketDelimiter("\n"));
    ASSERT_TRUE(echo.server.SetMaxPacketLen(10));
    ASSERT_TRUE(echo.server.RunTcpServer(IP, port));
    RawSocket other_peer;
    ASSERT_TRUE(other_peer.Connect(port));
    other_peer.Send("this line is too long\n");
    ASSERT_TRUE(WaitFor([&] { return echo.disconnected_cnt == 2; }));
    ASSERT_EQ(echo.log.GetCount(), 2u);
    EXPECT_EQ(echo.log.GetLast().level, LEVEL_WARNING);
    EXPECT_TRUE(Contains(echo.log.GetLast().msg, "too large")) << echo.log.GetLast().msg;
}

TEST_F(ErrorTest, SendDataOutsideOfTheCallbacks) {
    const int port = FreePort();
    ErrorLog log;
    std::atomic<Context*> ctx{nullptr};
    asock::ASockTcpServer server;
    log.Attach(server);
    server.SetCbOnClientConnected([&](Context* ctx_ptr) { ctx = ctx_ptr; });
    ASSERT_TRUE(server.RunTcpServer(IP, port));
    RawSocket peer;
    ASSERT_TRUE(peer.Connect(port));
    ASSERT_TRUE(WaitFor([&] { return ctx != nullptr; }));
    for (int i = 0; i < 3; i++) {
        EXPECT_TRUE(server.SendData(ctx, "x", 1));
    }
    ASSERT_EQ(log.GetCount(), 1u); // once per server
    EXPECT_EQ(log.GetLast().level, LEVEL_ERROR);
    EXPECT_TRUE(Contains(log.GetLast().msg, "SendDataById()"));
    server.StopServer();
}

// Prints LEVEL_ERROR only, and every problem once.
TEST_F(ErrorTest, DefaultOutput) {
    const int port = FreePort();
    testing::internal::CaptureStderr();
    std::string address;
    {
        std::atomic<int> disconnected_cnt{0};
        asock::ASockTcpServer server; // no callback for the data
        server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; });
        EXPECT_TRUE(server.RunTcpServer(IP, port));
        for (int i = 0; i < 5; i++) {
            RawSocket peer;
            EXPECT_TRUE(peer.Connect(port));
            peer.Send(MakePacket("a") + MakePacket("b") + INVALID_HEADER);
            EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == i + 1; }));
        }
        EXPECT_EQ(server.GetLastErrMsg(), "invalid packet header received");
        server.StopServer();

        asock::ASockTcpServer raw_server;
        raw_server.SetRawMode(true);
        raw_server.SetCbOnRecvedRawData([](Context*, const char*, size_t len) { return len + 1; });
        raw_server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; });
        EXPECT_TRUE(raw_server.RunTcpServer(IP, port));
        RawSocket peer;
        EXPECT_TRUE(peer.Connect(port));
        address = peer.GetAddress();
        peer.Send("x");
        EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 6; }));
    }
    const std::string output = testing::internal::GetCapturedStderr();
    EXPECT_EQ(std::count(output.begin(), output.end(), '\n'), 2) << output;
    EXPECT_TRUE(Contains(output, "OnRecvedCompleteData not implemented")) << output;
    EXPECT_TRUE(Contains(output, "more than it was given] (client " + address + ")")) << output;
    EXPECT_FALSE(Contains(output, "invalid packet header")) << output;
}

////////////////////////////////////////////////////////////////////////////////
// Inheritance
////////////////////////////////////////////////////////////////////////////////
class InheritingServer : public asock::ASockTcpServer {
  public:
    ~InheritingServer() override { StopServer(); }
    ErrorLog log;
  private:
    void OnError(const ErrorInfo& error) override { log.Add(error); }
};

TEST_F(ErrorTest, Inheritance) {
    const int port = FreePort();
    testing::internal::CaptureStderr();
    {
        InheritingServer server;
        EXPECT_TRUE(server.RunTcpServer(IP, port));
        RawSocket peer;
        EXPECT_TRUE(peer.Connect(port));
        peer.Send(MakePacket("no callback") + INVALID_HEADER);
        EXPECT_TRUE(server.log.Wait(2));
        const std::vector<ErrorInfo> errors = server.log.Get();
        ASSERT_EQ(errors.size(), 2u);
        EXPECT_EQ(errors[0].level, LEVEL_ERROR);
        EXPECT_EQ(errors[0].msg, "OnRecvedCompleteData not implemented");
        EXPECT_EQ(errors[1].msg, "invalid packet header received");
    }
    EXPECT_EQ(testing::internal::GetCapturedStderr(), "");
}

////////////////////////////////////////////////////////////////////////////////
// If a function returns false, only GetLastErrMsg() tells the reason.
////////////////////////////////////////////////////////////////////////////////
TEST_F(ErrorTest, ReturnedErrorsAreNotReported) {
    const int port = FreePort();
    ErrorLog log;
    testing::internal::CaptureStderr();
    {
        asock::ASockTcpServer server;
        log.Attach(server);
        EXPECT_TRUE(server.RunTcpServer(IP, port));
        asock::ASockTcpServer second_server;
        log.Attach(second_server);
        EXPECT_FALSE(second_server.RunTcpServer("1.2.3", port));
        EXPECT_NE(second_server.GetLastErrMsg(), "");
        EXPECT_FALSE(second_server.RunTcpServer(IP, port));
        EXPECT_NE(second_server.GetLastErrMsg(), "");
        EXPECT_FALSE(server.SendDataById(12345, "x", 1));

        asock::ASockIpcServer ipc_server;
        log.Attach(ipc_server);
        const std::string path = "no_such_folder/error.sock";
        EXPECT_FALSE(ipc_server.RunIpcServer(path.c_str()));
        EXPECT_NE(ipc_server.GetLastErrMsg(), "");
        EXPECT_FALSE(ipc_server.RunIpcServer("error.sock", 1024, 0));
        EXPECT_NE(ipc_server.GetLastErrMsg(), "");

        asock::ASockTcpClient client;
        log.Attach(client);
        const int unused_port = FreePort();
        EXPECT_FALSE(client.InitTcpClient(IP, unused_port, 3));
        EXPECT_NE(client.GetLastErrMsg(), "");
        EXPECT_FALSE(client.SendToServer("x", 1));
        asock::ASockIpcClient ipc_client;
        log.Attach(ipc_client);
        EXPECT_FALSE(ipc_client.InitIpcClient("no_such_file.sock", 3));
        EXPECT_NE(ipc_client.GetLastErrMsg(), "");
    }
    EXPECT_EQ(testing::internal::GetCapturedStderr(), "");
    EXPECT_EQ(log.GetCount(), 0u) << log.GetLast().msg;
}

////////////////////////////////////////////////////////////////////////////////
// UDP
////////////////////////////////////////////////////////////////////////////////
TEST_F(ErrorTest, InvalidDatagrams) {
    const int port = FreePort(SOCK_DGRAM);
    ErrorLog log;
    asock::ASockUdpServer server;
    log.Attach(server);
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        return server.SendData(ctx_ptr, data, len);
    });
    ASSERT_TRUE(server.RunUdpServer(IP, port, 1024));
    RawSocket peer(SOCK_DGRAM);
    ASSERT_TRUE(peer.Connect(port));
    RawSocket other_peer(SOCK_DGRAM);
    ASSERT_TRUE(other_peer.Connect(port));
    peer.Send("abc");
    ASSERT_TRUE(log.Wait(1));
    EXPECT_EQ(log.GetLast().msg, "invalid datagram received (too short)");
    EXPECT_EQ(log.GetLast().client_address, peer.GetAddress());
    other_peer.Send(MakePacket("wrong length") + "x");
    ASSERT_TRUE(log.Wait(2));
    EXPECT_EQ(log.GetLast().msg, "invalid datagram received (malformed or truncated)");
    EXPECT_EQ(log.GetLast().client_address, other_peer.GetAddress());
    for (const ErrorInfo& error : log.Get()) {
        EXPECT_EQ(error.level, LEVEL_WARNING);
        EXPECT_EQ(error.connection_id, 0u);
    }
    peer.Send(MakePacket("still working"));
    EXPECT_EQ(peer.Recv(), MakePacket("still working"));
    server.StopServer();
    EXPECT_EQ(log.GetCount(), 2u);
}

TEST_F(ErrorTest, InvalidDatagramFromServer) {
    RawSocket raw_server(SOCK_DGRAM);
    ASSERT_TRUE(raw_server.Bind(0));
    ErrorLog log;
    asock::ASockUdpClient client;
    log.Attach(client);
    ASSERT_TRUE(client.InitUdpClient(IP, static_cast<unsigned short>(raw_server.GetPort()), 1024));
    ASSERT_TRUE(client.SendToServer("x", 1));
    asock::SocketAddress address;
    socklen_t len = sizeof(address);
    char buffer[100];
    ASSERT_GT(recvfrom(raw_server.Get(), buffer, sizeof(buffer), 0, (asock::SOCKADDR*)&address,
                       &len), 0);
    ASSERT_EQ(sendto(raw_server.Get(), "abc", 3, 0, (const asock::SOCKADDR*)&address, len), 3);
    ASSERT_TRUE(log.Wait(1));
    EXPECT_EQ(log.GetLast().msg, "invalid datagram received (too short)");
    EXPECT_EQ(log.GetLast().client_address, ""); // it is not a client
    EXPECT_TRUE(client.IsConnected());
    client.Disconnect();
}

////////////////////////////////////////////////////////////////////////////////
// Clients
////////////////////////////////////////////////////////////////////////////////
TEST_F(ErrorTest, ClientTellsWhyTheConnectionWasLost) {
    RawSocket listener;
    ASSERT_TRUE(listener.Bind(0) && listener.Listen());
    ErrorLog log;
    asock::ASockTcpClient client;
    log.Attach(client);
    client.SetCbOnDisconnectedFromServer([&] { log.AddEvent("disconnected"); });
    ASSERT_TRUE(client.InitTcpClient(IP, static_cast<unsigned short>(listener.GetPort())));
    const asock::SOCKET_T sock = listener.Accept();
    RawSocket::Send(sock, INVALID_HEADER);
    ASSERT_TRUE(WaitFor([&] { return log.GetEvents().size() == 2; }));
    RawSocket::Close(sock);
    EXPECT_EQ(log.GetEvents(), (std::vector<std::string>{"error", "disconnected"}));
    const ErrorInfo error = log.GetLast();
    EXPECT_EQ(error.level, LEVEL_WARNING);
    EXPECT_EQ(error.msg, "invalid packet header received");
    EXPECT_EQ(error.connection_id, 0u);
    EXPECT_EQ(error.client_address, "");
    client.Disconnect();

    // The server closes the connection : this is not an error.
    ASSERT_TRUE(client.InitTcpClient(IP, static_cast<unsigned short>(listener.GetPort())));
    RawSocket::Close(listener.Accept());
    ASSERT_TRUE(WaitFor([&] { return log.GetEvents().size() == 3; }));
    EXPECT_EQ(log.GetEvents().back(), "disconnected");
    EXPECT_EQ(log.GetCount(), 1u);
}

TEST_F(ErrorTest, EveryFailedReconnectIsReported) {
    const int port = FreePort();
    ErrorLog log;
    std::unique_ptr<TcpEchoServer> echo(new TcpEchoServer());
    ASSERT_TRUE(echo->server.RunTcpServer(IP, port));
    asock::ASockTcpClient client;
    log.Attach(client);
    ASSERT_TRUE(client.SetAutoReconnect(50, 50));
    ASSERT_TRUE(client.InitTcpClient(IP, static_cast<unsigned short>(port)));
    echo.reset();
    ASSERT_TRUE(log.Wait(3));
    client.Disconnect();
    const std::vector<ErrorInfo> errors = log.Get();
    for (const ErrorInfo& error : errors) {
        EXPECT_EQ(error.level, LEVEL_WARNING);
        EXPECT_EQ(error.msg.find("connecting again failed : "), 0u) << error.msg;
        EXPECT_GT(error.msg.length(), 30u) << error.msg; // with the reason
        EXPECT_EQ(error.msg.find('\n'), std::string::npos) << error.msg;
        EXPECT_EQ(error.client_address, "");
    }
    SleepMs(200);
    EXPECT_EQ(log.GetCount(), errors.size());
}

////////////////////////////////////////////////////////////////////////////////
// What is allowed in the callback
////////////////////////////////////////////////////////////////////////////////
TEST_F(ErrorTest, CallbackMayUseTheServer) {
    for (const size_t thread_cnt : {1u, 4u}) {
        const int port = FreePort();
        std::atomic<int> reported_cnt{0};
        std::atomic<bool> is_stopping{false};
        std::atomic<uint64_t> listener_id{0};
        TcpEchoServer echo;
        ASSERT_TRUE(echo.server.SetServerThreadCount(thread_cnt));
        echo.server.SetCbOnError([&](const ErrorInfo& error) {
            const std::string text = "goodbye " + error.client_address;
            EXPECT_TRUE(echo.server.SendDataById(listener_id, text.data(), text.length()));
            echo.server.SendDataById(error.connection_id, "x", 1); // closed already, or not
            echo.server.DisconnectById(error.connection_id);
            EXPECT_NE(echo.server.GetLastErrMsg(), "");
            if (is_stopping) {
                echo.server.StopServer();
            }
            reported_cnt++;
        });
        ASSERT_TRUE(echo.server.RunTcpServer(IP, port));
        RawSocket listener;
        ASSERT_TRUE(listener.Connect(port));
        ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == 1; }));
        listener_id = echo.last_id.load();
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        const std::string address = peer.GetAddress();
        peer.Send(INVALID_HEADER);
        ASSERT_TRUE(WaitFor([&] { return reported_cnt == 1; }));
        EXPECT_EQ(listener.Recv(), MakePacket("goodbye " + address));
        is_stopping = true;
        RawSocket last_peer;
        ASSERT_TRUE(last_peer.Connect(port));
        last_peer.Send(INVALID_HEADER);
        ASSERT_TRUE(WaitFor([&] { return !echo.server.IsServerRunning(); }));
    }
}

////////////////////////////////////////////////////////////////////////////////
// Files : the callbacks only tell that it failed.
////////////////////////////////////////////////////////////////////////////////
TEST_F(ErrorTest, FileCanNotBeSaved) {
    const int port = FreePort();
    const std::string path = "error_" + std::to_string(getpid()) + ".txt";
    std::ofstream(path) << "content";
    TcpEchoServer echo;
    std::atomic<int> failed_cnt{0};
    echo.server.SetCbOnFileOffered([](Context*, const asock::FileInfo&) {
        return std::string("no_such_folder/file.txt");
    });
    echo.server.SetCbOnFileReceived([&](Context*, const asock::FileInfo&, bool is_ok) {
        failed_cnt += is_ok ? 0 : 1;
    });
    ASSERT_TRUE(echo.server.RunTcpServer(IP, port));
    asock::ASockTcpClient client;
    ASSERT_TRUE(client.InitTcpClient(IP, static_cast<unsigned short>(port)));
    ASSERT_TRUE(client.SendFileToServer(path)) << client.GetLastErrMsg();
    ASSERT_TRUE(WaitFor([&] { return failed_cnt == 1; }));
    ASSERT_EQ(echo.log.GetCount(), 1u);
    EXPECT_EQ(echo.log.GetLast().level, LEVEL_WARNING);
    EXPECT_TRUE(Contains(echo.log.GetLast().msg, "no_such_folder")) << echo.log.GetLast().msg;
    EXPECT_EQ(echo.log.GetLast().connection_id, echo.last_id);
    client.Disconnect();
    std::remove(path.c_str());
}

////////////////////////////////////////////////////////////////////////////////
// WebSocket
////////////////////////////////////////////////////////////////////////////////
class WebSocketServer : public asock::ASockWebSocketServer {
  public:
    void SetHandshakeTimeout(int secs) { tls_handshake_timeout_secs_ = secs; }
};

TEST_F(ErrorTest, WebSocketErrors) {
    const std::string request =
        "GET /chat HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    const int port = FreePort();
    ErrorLog log;
    std::atomic<uint64_t> last_id{0};
    std::atomic<int> disconnected_cnt{0};
    WebSocketServer server;
    log.Attach(server);
    server.SetHandshakeTimeout(1);
    server.SetCbOnWebSocketRequest([](Context*, const asock::WebSocketRequest& websocket_request) {
        return websocket_request.path != "/forbidden";
    });
    server.SetCbOnClientConnected([&](Context* ctx_ptr) { last_id = ctx_ptr->connection_id; });
    server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; });
    ASSERT_TRUE(server.RunWebSocketServer(IP, port)) << server.GetLastErrMsg();
    { // a normal web browser
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send("GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        ASSERT_TRUE(log.Wait(1));
        EXPECT_EQ(log.GetLast().msg.find("websocket handshake error [4"), 0u) << log.GetLast().msg;
        EXPECT_EQ(log.GetLast().connection_id, 0u);
        EXPECT_EQ(log.GetLast().client_address, peer.GetAddress());
    }
    { // refused by the user
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send(std::string(request).replace(4, 5, "/forbidden"));
        EXPECT_TRUE(Contains(peer.RecvAll(), "403"));
    }
    { // a frame without a mask
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        peer.Send(request);
        ASSERT_TRUE(Contains(peer.Recv(), "101"));
        ASSERT_TRUE(WaitFor([&] { return last_id != 0; }));
        peer.Send("\x81\x02hi");
        peer.RecvAll();
        peer.Close();
        ASSERT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }));
        ASSERT_EQ(log.GetCount(), 2u);
        EXPECT_EQ(log.GetLast().msg, "websocket error [closed with code 1002]");
        EXPECT_EQ(log.GetLast().connection_id, last_id);
    }
    { // sends nothing
        RawSocket peer;
        ASSERT_TRUE(peer.Connect(port));
        const std::string address = peer.GetAddress();
        EXPECT_EQ(peer.RecvAll(), "");
        ASSERT_TRUE(log.Wait(3));
        EXPECT_EQ(log.GetLast().level, LEVEL_WARNING);
        EXPECT_EQ(log.GetLast().msg, "handshake error [not completed in time]");
        EXPECT_EQ(log.GetLast().client_address, address);
    }
    server.StopServer();
    EXPECT_EQ(log.GetCount(), 3u);
}

////////////////////////////////////////////////////////////////////////////////
// Problems of the whole server
////////////////////////////////////////////////////////////////////////////////
#ifndef _WIN32
class FileLimit {
  public:
    FileLimit() { getrlimit(RLIMIT_NOFILE, &old_limit_); }
    ~FileLimit() { setrlimit(RLIMIT_NOFILE, &old_limit_); }
    // No more files can be opened.
    void Reach() {
        const int next_fd = open("/dev/null", O_RDONLY);
        close(next_fd);
        struct rlimit limit = old_limit_;
        limit.rlim_cur = static_cast<rlim_t>(next_fd);
        ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &limit), 0);
    }
    void Restore() { ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &old_limit_), 0); }

  private:
    struct rlimit old_limit_;
};

// It is tried again every 10 ms, but reported once.
TEST_F(ErrorTest, TooManyOpenFiles) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.SetServerThreadCount(4));
    ASSERT_TRUE(echo.server.RunTcpServer(IP, port));
    FileLimit limit;
    for (int round = 0; round < 2; round++) {
        std::unique_ptr<RawSocket> peer(new RawSocket);
        limit.Reach();
        ASSERT_TRUE(peer->Connect(port));
        ASSERT_TRUE(echo.log.Wait(round + 1));
        SleepMs(200);
        EXPECT_EQ(echo.log.GetCount(), static_cast<size_t>(round + 1));
        EXPECT_EQ(echo.log.GetLast().level, LEVEL_ERROR);
        EXPECT_EQ(echo.log.GetLast().msg.find("accept error ["), 0u) << echo.log.GetLast().msg;
        limit.Restore();
#ifdef __APPLE__
        // macOS has closed the connection, because it could not be accepted.
        peer.reset(new RawSocket);
        ASSERT_TRUE(peer->Connect(port));
#endif
        ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == round + 1; }));
        // Closing the connection makes room for a file : not during the next round.
        peer->Close();
        ASSERT_TRUE(WaitFor([&] { return echo.server.GetCountOfClients() == 0; }));
        SleepMs(50);
    }
    EXPECT_TRUE(echo.server.IsServerRunning());
}
#endif

#if defined(__linux__) && !defined(__SANITIZE_THREAD__)
// Makes the epoll descriptors of this process unusable.
void BreakEpoll() {
    const int null_fd = open("/dev/null", O_RDONLY);
    for (int fd = 0; fd < 1000; fd++) {
        char name[100];
        const ssize_t len = readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), name,
                                     sizeof(name));
        if (len > 0 && Contains(std::string(name, static_cast<size_t>(len)), "eventpoll")) {
            dup2(null_fd, fd);
        }
    }
    close(null_fd);
}

TEST_F(ErrorTest, ServerStopsUnexpectedly) {
    const int port = FreePort();
    TcpEchoServer echo;
    ASSERT_TRUE(echo.server.SetServerThreadCount(4));
    ASSERT_TRUE(echo.server.RunTcpServer(IP, port));
    ErrorLog udp_log;
    asock::ASockUdpServer udp_server;
    udp_log.Attach(udp_server);
    ASSERT_TRUE(udp_server.RunUdpServer(IP, FreePort(SOCK_DGRAM), 1024));
    SleepMs(50);
    BreakEpoll();
    ASSERT_TRUE(WaitFor([&] {
        return !echo.server.IsServerRunning() && !udp_server.IsServerRunning();
    }));
    ASSERT_EQ(echo.log.GetCount(), 1u); // not once for every thread
    EXPECT_EQ(echo.log.GetLast().level, LEVEL_ERROR);
    EXPECT_EQ(echo.log.GetLast().msg.find("the server has stopped : epoll wait error ["), 0u)
        << echo.log.GetLast().msg;
    ASSERT_EQ(udp_log.GetCount(), 1u);
    EXPECT_EQ(udp_log.GetLast().msg.find("the server has stopped : epoll wait error ["), 0u);
    udp_server.StopServer();
}
#endif

} // namespace
