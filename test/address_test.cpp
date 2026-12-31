// Tests of host names, IPv6 addresses and GetClientAddress().
// AddressTest : finding addresses and connecting. AddressSocketTest : servers and clients.
// Everything uses the loopback addresses. TLS is tested in tls_test.cpp.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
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
#endif

namespace {

using asock::Context;
using asock::SocketAddress;
using Clock = std::chrono::steady_clock;

////////////////////////////////////////////////////////////////////////////////
bool WaitFor(const std::function<bool()>& condition, int timeout_ms = 5000) {
    for (int waited = 0; waited < timeout_ms; waited += 5) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return condition();
}

long long ElapsedMs(const Clock::time_point& start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

void CloseSocket(asock::SOCKET_T sock) {
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
}

SocketAddress MakeAddress(const std::string& ip, int port) {
    SocketAddress address;
    memset(&address, 0x00, sizeof(address));
    EXPECT_TRUE(asock::ParseIp(ip, port, &address)) << ip;
    return address;
}

// "ip port", what the servers of these tests answer
std::string ToText(const SocketAddress& address) {
    std::string ip;
    int port = 0;
    return asock::GetAddressText(address, &ip, &port) ? ip + " " + std::to_string(port) : "none";
}

// A listening socket. Nobody accepts, but clients are connected.
class Listener {
  public:
    explicit Listener(const std::string& ip, int type = SOCK_STREAM) {
        const SocketAddress address = MakeAddress(ip, 0); // the system chooses a port
        sock_ = socket(address.v4.sin_family, type, 0);
        is_ok = bind(sock_, (const asock::SOCKADDR*)&address, address.GetLen()) == 0 &&
                (type == SOCK_DGRAM || listen(sock_, 5) == 0);
        SocketAddress bound = address;
        socklen_t len = sizeof(bound);
        getsockname(sock_, (asock::SOCKADDR*)&bound, &len);
        port = ntohs(bound.v4.sin_family == AF_INET6 ? bound.v6.sin6_port : bound.v4.sin_port);
    }
    ~Listener() { CloseSocket(sock_); }
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;

    bool is_ok {false};
    int  port {0};

  private:
    asock::SOCKET_T sock_;
};

// A port that nobody uses. UDP needs SOCK_DGRAM : Windows reserves some ports for UDP only.
int FreePort(int type = SOCK_STREAM) { return Listener("127.0.0.1", type).port; }

bool HasIpv6() { return Listener("::1").is_ok; }

////////////////////////////////////////////////////////////////////////////////
// A plain TCP client that knows its own address
class Peer {
  public:
    ~Peer() { Close(); }

    bool Connect(const std::string& ip, int port) {
        const SocketAddress address = MakeAddress(ip, port);
        sock_ = socket(address.v4.sin_family, SOCK_STREAM, 0);
        is_open_ = true;
#ifdef _WIN32
        const DWORD timeout = 5000;
#else
        struct timeval timeout;
        timeout.tv_sec = 5;
        timeout.tv_usec = 0;
#endif
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
        return connect(sock_, (const asock::SOCKADDR*)&address, address.GetLen()) == 0;
    }
    std::string GetOwnAddress() const {
        SocketAddress address = {};
        socklen_t len = sizeof(address);
        getsockname(sock_, (asock::SOCKADDR*)&address, &len);
        return ToText(address);
    }
    void Send(const std::string& data) {
        const auto sent_len = send(sock_, data.data(), static_cast<int>(data.length()), 0);
        EXPECT_EQ(static_cast<size_t>(sent_len), data.length());
    }
    std::string Recv(size_t len) {
        std::string data;
        char buffer[4096];
        while (data.length() < len) {
            const auto recved_len = recv(sock_, buffer,
                                         static_cast<int>(std::min<size_t>(
                                             sizeof(buffer), len - data.length())), 0);
            if (recved_len <= 0) {
                break;
            }
            data.append(buffer, static_cast<size_t>(recved_len));
        }
        return data;
    }
    // Sends one packet and returns the one that the server answers.
    std::string Ask(const std::string& data) {
        Send(std::string("\0\0\0", 3) + static_cast<char>(data.length()) + data);
        const std::string header = Recv(4);
        return header.length() == 4 ? Recv(static_cast<unsigned char>(header[3])) : "";
    }
    void Close() {
        if (is_open_) {
            CloseSocket(sock_);
        }
        is_open_ = false;
    }

  private:
    asock::SOCKET_T sock_ {0};
    bool            is_open_ {false};
};

////////////////////////////////////////////////////////////////////////////////
// Answers every packet with the address of the client. Remembers what the callbacks were told.
template <typename ServerT>
class AddressServer : public ServerT {
  public:
    ~AddressServer() override { this->StopServer(); }

    std::string GetText(Context* ctx_ptr) {
        std::string ip;
        int port = 0;
        if (!this->GetClientAddress(ctx_ptr, &ip, &port)) {
            return "none";
        }
        std::string only_ip;
        EXPECT_TRUE(this->GetClientAddress(ctx_ptr, &only_ip));
        EXPECT_EQ(only_ip, ip);
        return ip + " " + std::to_string(port);
    }
    size_t DisconnectedCnt() {
        std::lock_guard<std::mutex> guard(lock_);
        return disconnected_.size();
    }
    std::multiset<std::string> GetConnected() {
        std::lock_guard<std::mutex> guard(lock_);
        return connected_;
    }
    std::multiset<std::string> GetDisconnected() {
        std::lock_guard<std::mutex> guard(lock_);
        return disconnected_;
    }

  private:
    void OnClientConnected(Context* ctx_ptr) override {
        const std::string text = GetText(ctx_ptr);
        std::lock_guard<std::mutex> guard(lock_);
        connected_.insert(text);
    }
    void OnClientDisconnected(Context* ctx_ptr) override {
        const std::string text = GetText(ctx_ptr);
        std::lock_guard<std::mutex> guard(lock_);
        disconnected_.insert(text);
    }
    bool OnRecvedCompleteData(Context* ctx_ptr, const char* const, size_t) override {
        const std::string text = GetText(ctx_ptr);
        return this->SendData(ctx_ptr, text.data(), text.length());
    }
    std::mutex                 lock_;
    std::multiset<std::string> connected_;
    std::multiset<std::string> disconnected_;
};

// Sends one packet and returns the answer.
template <typename ClientT>
class AskingClient : public ClientT {
  public:
    ~AskingClient() override { this->Disconnect(); }

    std::string Ask() {
        const size_t old_cnt = recv_cnt_;
        EXPECT_TRUE(this->SendToServer("?", 1)) << this->GetLastErrMsg();
        if (!WaitFor([&] { return recv_cnt_ > old_cnt; })) {
            return "";
        }
        std::lock_guard<std::mutex> guard(lock_);
        return answer_;
    }

  private:
    bool OnRecvedCompleteData(Context*, const char* const data, size_t len) override {
        std::lock_guard<std::mutex> guard(lock_);
        answer_.assign(data, len);
        recv_cnt_++;
        return true;
    }
    std::mutex          lock_;
    std::string         answer_;
    std::atomic<size_t> recv_cnt_ {0};
};

using TcpServer = AddressServer<asock::ASockTcpServer>;
using UdpServer = AddressServer<asock::ASockUdpServer>;
using TcpClient = AskingClient<asock::ASockTcpClient>;
using UdpClient = AskingClient<asock::ASockUdpClient>;

std::string GetIp(const std::string& text) { return text.substr(0, text.find(' ')); }

////////////////////////////////////////////////////////////////////////////////
class AddressTest : public ::testing::Test {
  protected:
#ifdef _WIN32
    void SetUp() override {
        WSADATA wsa_data;
        ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa_data), 0);
    }
    void TearDown() override { WSACleanup(); }
#endif
    static bool Resolve(const std::string& host, int timeout_ms,
                        std::vector<SocketAddress>* addresses, std::string* err_msg) {
        return asock::ResolveHost(host, 9990, Clock::now() + std::chrono::milliseconds(timeout_ms),
                                  [](int) { return std::string("error text"); },
                                  addresses, err_msg);
    }
    static asock::SOCKET_T Connect(asock::AddressConnector& connector,
                                   const std::vector<SocketAddress>& addresses, int timeout_ms,
                                   bool is_prepared = true,
                                   const std::function<bool()>& is_cancelled = nullptr) {
        return connector.Connect(addresses, Clock::now() + std::chrono::milliseconds(timeout_ms),
                                 [is_prepared](asock::SOCKET_T sock) {
#ifdef _WIN32
            u_long on = 1;
            return ioctlsocket(sock, FIONBIO, &on) == 0 && is_prepared;
#else
            return fcntl(sock, F_SETFL, O_NONBLOCK) == 0 && is_prepared;
#endif
        }, is_cancelled);
    }
    static int GetPeerPort(asock::SOCKET_T sock) {
        SocketAddress address = {};
        socklen_t len = sizeof(address);
        EXPECT_EQ(getpeername(sock, (asock::SOCKADDR*)&address, &len), 0);
        return ntohs(address.v4.sin_port);
    }
};
using AddressSocketTest = AddressTest;

////////////////////////////////////////////////////////////////////////////////
// addresses
////////////////////////////////////////////////////////////////////////////////
TEST_F(AddressTest, ParsesIp) {
    const std::vector<std::pair<std::string, std::string>> valid = {
        {"127.0.0.1", "127.0.0.1"}, {"0.0.0.0", "0.0.0.0"},
        {"255.255.255.255", "255.255.255.255"},
        {"::", "::"}, {"::1", "::1"}, {"2001:DB8:0:0::5", "2001:db8::5"},
        {"::ffff:192.168.0.5", "192.168.0.5"}}; // an IPv4 client of an IPv6 server
    for (const auto& ip : valid) {
        const SocketAddress address = MakeAddress(ip.first, 9990);
        const bool is_v6 = ip.first.find(':') != std::string::npos;
        EXPECT_EQ(address.v4.sin_family, is_v6 ? AF_INET6 : AF_INET) << ip.first;
        EXPECT_EQ(static_cast<size_t>(address.GetLen()),
                  is_v6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in)) << ip.first;
        EXPECT_EQ(ToText(address), ip.second + " 9990");
    }
    for (const char* ip : {"", "localhost", "127.0.0.300", "1.2.3.4.5", "::1::", "[::1]", ":",
                           "127.0.0.1:80", "http://127.0.0.1"}) {
        SocketAddress address;
        EXPECT_FALSE(asock::ParseIp(ip, 9990, &address)) << ip;
    }
}

TEST_F(AddressTest, HasNoTextForOtherFamilies) {
    SocketAddress address = {};
    std::string ip = "unchanged";
    int port = 7;
    EXPECT_FALSE(asock::GetAddressText(address, &ip, &port));
    address.v4.sin_family = AF_UNIX;
    EXPECT_FALSE(asock::GetAddressText(address, &ip, &port));
    EXPECT_EQ(ip, "unchanged");
    EXPECT_EQ(port, 7);
}

// They must not be looked up : that would take a while, and a server could answer.
TEST_F(AddressTest, ReportsTypingErrorsAtOnce) {
    for (const char* host : {"", "127.0.0.300", "1.2.3.4.5", "1.2.3.4.", "[::1]", "::1::", "a b",
                             "127.0.0.1:80", "http://localhost", "localhost/", "fe80::1%",
                             "fe80::1%nosuchif"}) {
        std::vector<SocketAddress> addresses;
        std::string err_msg;
        EXPECT_FALSE(Resolve(host, 5000, &addresses, &err_msg)) << host;
        EXPECT_EQ(err_msg, "invalid ip address or host name [" + std::string(host) + "]");
        EXPECT_TRUE(addresses.empty());
    }
}

TEST_F(AddressTest, ResolvesLocalhost) {
    std::vector<SocketAddress> addresses;
    std::string err_msg;
    ASSERT_TRUE(Resolve("localhost", 5000, &addresses, &err_msg)) << err_msg;
    ASSERT_FALSE(addresses.empty());
    for (const SocketAddress& address : addresses) {
        const std::string text = ToText(address);
        EXPECT_TRUE(text == "127.0.0.1 9990" || text == "::1 9990") << text;
    }
}

// The names below .invalid never exist (RFC 6761).
TEST_F(AddressTest, ReportsUnknownNames) {
    std::vector<SocketAddress> addresses;
    std::string err_msg;
    EXPECT_FALSE(Resolve("asock.invalid", 10000, &addresses, &err_msg));
    EXPECT_NE(err_msg.find("asock.invalid"), std::string::npos) << err_msg;
}

// The lookup itself can not be interrupted, but nobody has to wait for it.
TEST_F(AddressTest, DoesNotWaitLongerThanTheDeadline) {
    std::vector<SocketAddress> addresses;
    std::string err_msg;
    const Clock::time_point start = Clock::now();
    EXPECT_FALSE(Resolve("deadline.asock.invalid", 0, &addresses, &err_msg));
    EXPECT_LT(ElapsedMs(start), 1000);
    EXPECT_NE(err_msg.find("deadline.asock.invalid"), std::string::npos) << err_msg;
}

////////////////////////////////////////////////////////////////////////////////
// connecting to several addresses
////////////////////////////////////////////////////////////////////////////////
TEST_F(AddressTest, UsesTheFirstAddress) {
    Listener first("127.0.0.1");
    Listener second("127.0.0.1");
    asock::AddressConnector connector;
    const asock::SOCKET_T sock = Connect(connector, {MakeAddress("127.0.0.1", first.port),
                                                     MakeAddress("127.0.0.1", second.port)}, 5000);
    ASSERT_NE(sock, asock::NO_SOCKET);
    EXPECT_EQ(GetPeerPort(sock), first.port);
    EXPECT_TRUE(connector.errors.empty());
    CloseSocket(sock);
}

// Windows needs 2 seconds to report a refused connection, the next address must not wait for it.
TEST_F(AddressTest, SkipsRefusedAddress) {
    const int refused_port = FreePort();
    Listener listener("127.0.0.1");
    asock::AddressConnector connector;
    const Clock::time_point start = Clock::now();
    const asock::SOCKET_T sock = Connect(connector, {MakeAddress("127.0.0.1", refused_port),
                                                     MakeAddress("127.0.0.1", listener.port)}, 5000);
    ASSERT_NE(sock, asock::NO_SOCKET);
    EXPECT_LT(ElapsedMs(start), 1500);
    EXPECT_EQ(GetPeerPort(sock), listener.port);
    CloseSocket(sock);
}

// 192.0.2.1 (TEST-NET-1) is reserved for documentation : nobody answers.
TEST_F(AddressTest, SkipsSilentAddress) {
    Listener listener("127.0.0.1");
    asock::AddressConnector connector;
    const Clock::time_point start = Clock::now();
    const asock::SOCKET_T sock = Connect(connector, {MakeAddress("192.0.2.1", 81),
                                                     MakeAddress("127.0.0.1", listener.port)}, 5000);
    ASSERT_NE(sock, asock::NO_SOCKET);
    EXPECT_LT(ElapsedMs(start), 1500);
    EXPECT_EQ(GetPeerPort(sock), listener.port);
    CloseSocket(sock);
}

TEST_F(AddressTest, ReportsAllRefusedAddresses) {
    const int port = FreePort();
    const int other_port = FreePort();
    asock::AddressConnector connector;
    EXPECT_EQ(Connect(connector, {MakeAddress("127.0.0.1", port),
                                  MakeAddress("127.0.0.1", other_port)}, 10000), asock::NO_SOCKET);
    ASSERT_EQ(connector.errors.size(), 2u);
    for (const auto& error : connector.errors) {
#ifdef _WIN32
        EXPECT_EQ(error.second, WSAECONNREFUSED);
#else
        EXPECT_EQ(error.second, ECONNREFUSED);
#endif
    }
}

TEST_F(AddressTest, GivesUpAtTheDeadline) {
    asock::AddressConnector connector;
    const Clock::time_point start = Clock::now();
    EXPECT_EQ(Connect(connector, {MakeAddress("192.0.2.1", 81), MakeAddress("192.0.2.1", 82),
                                  MakeAddress("192.0.2.1", 83)}, 400), asock::NO_SOCKET);
    EXPECT_LT(ElapsedMs(start), 1500);
}

TEST_F(AddressTest, StopsIfCancelled) {
    asock::AddressConnector connector;
    const Clock::time_point start = Clock::now();
    EXPECT_EQ(Connect(connector, {MakeAddress("192.0.2.1", 81), MakeAddress("192.0.2.1", 82)},
                      30000, true, [&] { return ElapsedMs(start) >= 100; }), asock::NO_SOCKET);
    EXPECT_LT(ElapsedMs(start), 1500);
    Listener listener("127.0.0.1");
    EXPECT_EQ(Connect(connector, {MakeAddress("127.0.0.1", listener.port)}, 5000, true,
                      [] { return true; }), asock::NO_SOCKET);
}

TEST_F(AddressTest, ReportsUnusableSockets) {
    Listener listener("127.0.0.1");
    asock::AddressConnector connector;
    EXPECT_EQ(Connect(connector, {MakeAddress("127.0.0.1", listener.port)}, 5000, false),
              asock::NO_SOCKET);
    EXPECT_EQ(connector.errors.size(), 1u);
    EXPECT_EQ(Connect(connector, {}, 5000), asock::NO_SOCKET);
}

////////////////////////////////////////////////////////////////////////////////
// clients
////////////////////////////////////////////////////////////////////////////////
// On Windows, localhost is ::1 first. The server uses only IPv4.
TEST_F(AddressSocketTest, TcpClientConnectsToName) {
    TcpServer server;
    const int port = FreePort();
    ASSERT_TRUE(server.RunTcpServer("127.0.0.1", port)) << server.GetLastErrMsg();
    TcpClient client;
    const Clock::time_point start = Clock::now();
    ASSERT_TRUE(client.InitTcpClient("localhost", static_cast<unsigned short>(port)))
        << client.GetLastErrMsg();
    EXPECT_LT(ElapsedMs(start), 1500);
    EXPECT_EQ(GetIp(client.Ask()), "127.0.0.1");
}

TEST_F(AddressSocketTest, UdpClientPrefersIpv4) {
    UdpServer server;
    const int port = FreePort(SOCK_DGRAM);
    ASSERT_TRUE(server.RunUdpServer("127.0.0.1", port, 1024)) << server.GetLastErrMsg();
    UdpClient client;
    ASSERT_TRUE(client.InitUdpClient("localhost", static_cast<unsigned short>(port), 1024))
        << client.GetLastErrMsg();
    EXPECT_EQ(GetIp(client.Ask()), "127.0.0.1");
}

// The same client object must be usable after an error.
TEST_F(AddressSocketTest, ClientsReportWrongAddresses) {
    TcpServer server;
    const int port = FreePort();
    const unsigned short client_port = static_cast<unsigned short>(port);
    ASSERT_TRUE(server.RunTcpServer("127.0.0.1", port)) << server.GetLastErrMsg();
    TcpClient tcp;
    UdpClient udp;
    for (const char* host : {"127.0.0.300", "asock.invalid"}) {
        EXPECT_FALSE(tcp.InitTcpClient(host, client_port)) << host;
        EXPECT_NE(tcp.GetLastErrMsg().find(host), std::string::npos) << tcp.GetLastErrMsg();
        EXPECT_FALSE(tcp.IsConnected());
        EXPECT_FALSE(udp.InitUdpClient(host, client_port, 1024)) << host;
        EXPECT_NE(udp.GetLastErrMsg().find(host), std::string::npos) << udp.GetLastErrMsg();
        EXPECT_FALSE(udp.IsConnected());
    }
    ASSERT_TRUE(tcp.InitTcpClient("127.0.0.1", client_port)) << tcp.GetLastErrMsg();
    EXPECT_EQ(GetIp(tcp.Ask()), "127.0.0.1");
}

TEST_F(AddressSocketTest, ServersAcceptNoNames) {
    TcpServer tcp;
    UdpServer udp;
    for (const char* ip : {"localhost", "127.0.0.300", "", "[::1]"}) {
        EXPECT_FALSE(tcp.RunTcpServer(ip, FreePort())) << ip;
        EXPECT_EQ(tcp.GetLastErrMsg(), "invalid ip address [" + std::string(ip) + "]");
        EXPECT_FALSE(udp.RunUdpServer(ip, FreePort(SOCK_DGRAM), 1024)) << ip;
        EXPECT_EQ(udp.GetLastErrMsg(), "invalid ip address [" + std::string(ip) + "]");
    }
}

////////////////////////////////////////////////////////////////////////////////
// servers, GetClientAddress()
////////////////////////////////////////////////////////////////////////////////
// Every callback must be told the address of its own client, whichever thread handles it.
void CheckTcpServer(const std::string& bind_ip, const std::string& ip) {
    SCOPED_TRACE(bind_ip + ", client " + ip);
    TcpServer server;
    ASSERT_TRUE(server.SetServerThreadCount(3));
    const int port = FreePort();
    ASSERT_TRUE(server.RunTcpServer(bind_ip.c_str(), port)) << server.GetLastErrMsg();
    std::multiset<std::string> expected;
    for (int round = 0; round < 2; round++) { // the Contexts are used again
        std::vector<std::unique_ptr<Peer>> peers;
        for (int i = 0; i < 10; i++) {
            peers.emplace_back(new Peer);
            ASSERT_TRUE(peers.back()->Connect(ip, port));
            expected.insert(peers.back()->GetOwnAddress());
        }
        for (const auto& peer : peers) {
            const std::string own_address = peer->GetOwnAddress();
            EXPECT_EQ(GetIp(own_address), ip);
            EXPECT_EQ(peer->Ask("?"), own_address);
        }
        EXPECT_EQ(server.GetConnected(), expected);
        peers.clear();
        EXPECT_TRUE(WaitFor([&] { return server.DisconnectedCnt() == expected.size(); }));
        EXPECT_EQ(server.GetDisconnected(), expected);
    }
    TcpClient client;
    ASSERT_TRUE(client.InitTcpClient(ip.c_str(), static_cast<unsigned short>(port)))
        << client.GetLastErrMsg();
    EXPECT_EQ(GetIp(client.Ask()), ip);
}

void CheckUdpServer(const std::string& bind_ip, const std::string& ip) {
    SCOPED_TRACE(bind_ip + ", client " + ip);
    UdpServer server;
    const int port = FreePort(SOCK_DGRAM);
    ASSERT_TRUE(server.RunUdpServer(bind_ip.c_str(), port, 1024)) << server.GetLastErrMsg();
    UdpClient first;
    UdpClient second;
    for (UdpClient* client : {&first, &second}) {
        ASSERT_TRUE(client->InitUdpClient(ip.c_str(), static_cast<unsigned short>(port), 1024))
            << client->GetLastErrMsg();
    }
    const std::string first_address = first.Ask();
    const std::string second_address = second.Ask();
    EXPECT_EQ(GetIp(first_address), ip);
    EXPECT_EQ(GetIp(second_address), ip);
    EXPECT_NE(first_address, second_address);
    EXPECT_EQ(first.Ask(), first_address);
}

// An address that accepts IPv6 and IPv4 clients. "::" opens a port for everyone, then the
// firewall of Windows asks the user. The other one is tested there : only for this computer.
const char* GetDualStackIp() {
#ifdef _WIN32
    if (GetEnvironmentVariableA("CI", nullptr, 0) == 0) {
        return "::ffff:127.0.0.1";
    }
#endif
    return "::";
}

TEST_F(AddressSocketTest, TcpServerIpv4) { CheckTcpServer("127.0.0.1", "127.0.0.1"); }
TEST_F(AddressSocketTest, UdpServerIpv4) { CheckUdpServer("127.0.0.1", "127.0.0.1"); }

TEST_F(AddressSocketTest, TcpServerIpv6) {
    if (!HasIpv6()) {
        GTEST_SKIP() << "no IPv6 on this computer";
    }
    CheckTcpServer("::1", "::1");
}

TEST_F(AddressSocketTest, UdpServerIpv6) {
    if (!HasIpv6()) {
        GTEST_SKIP() << "no IPv6 on this computer";
    }
    CheckUdpServer("::1", "::1");
}

TEST_F(AddressSocketTest, TcpServerDualStack) {
    if (!HasIpv6()) {
        GTEST_SKIP() << "no IPv6 on this computer";
    }
    const std::string ip = GetDualStackIp();
    CheckTcpServer(ip, "127.0.0.1");
    if (ip == "::") {
        CheckTcpServer(ip, "::1");
    }
}

TEST_F(AddressSocketTest, UdpServerDualStack) {
    if (!HasIpv6()) {
        GTEST_SKIP() << "no IPv6 on this computer";
    }
    const std::string ip = GetDualStackIp();
    CheckUdpServer(ip, "127.0.0.1");
    if (ip == "::") {
        CheckUdpServer(ip, "::1");
    }
}

// Code that was written before GetClientAddress() existed
TEST_F(AddressSocketTest, UdpRemoteAddrIsKept) {
    asock::ASockUdpServer server;
    std::atomic<int> recv_cnt {0};
    server.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data, size_t len) {
        const sockaddr_in& address = ctx_ptr->udp_remote_addr;
        std::string ip;
        int port = 0;
        EXPECT_EQ(address.sin_family, AF_INET);
        EXPECT_EQ(ntohl(address.sin_addr.s_addr), 0x7F000001u);
        EXPECT_TRUE(server.GetClientAddress(ctx_ptr, &ip, &port));
        EXPECT_EQ(ntohs(address.sin_port), port);
        recv_cnt++;
        return server.SendData(ctx_ptr, data, len);
    });
    const int port = FreePort(SOCK_DGRAM);
    ASSERT_TRUE(server.RunUdpServer("127.0.0.1", port, 1024)) << server.GetLastErrMsg();
    UdpClient client;
    ASSERT_TRUE(client.InitUdpClient("127.0.0.1", static_cast<unsigned short>(port), 1024))
        << client.GetLastErrMsg();
    EXPECT_EQ(client.Ask(), "?");
    EXPECT_EQ(recv_cnt, 1);
}

////////////////////////////////////////////////////////////////////////////////
// The server knows the address before it accepts the connection : it can refuse it.
TEST_F(AddressSocketTest, WebSocketRequest) {
    const std::string ip = HasIpv6() ? "::1" : "127.0.0.1";
    asock::ASockWebSocketServer server;
    std::mutex lock;
    std::string address;
    std::atomic<bool> is_blocked {false};
    server.SetCbOnWebSocketRequest([&](Context* ctx_ptr, const asock::WebSocketRequest&) {
        std::string client_ip;
        int client_port = 0;
        EXPECT_TRUE(server.GetClientAddress(ctx_ptr, &client_ip, &client_port));
        std::lock_guard<std::mutex> guard(lock);
        address = client_ip + " " + std::to_string(client_port);
        return !is_blocked;
    });
    server.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) { return true; });
    const int port = FreePort();
    ASSERT_TRUE(server.RunWebSocketServer(ip.c_str(), port)) << server.GetLastErrMsg();
    for (const std::string status : {"HTTP/1.1 101", "HTTP/1.1 403"}) {
        is_blocked = status == "HTTP/1.1 403";
        Peer peer;
        ASSERT_TRUE(peer.Connect(ip, port));
        peer.Send("GET / HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
                  "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                  "Sec-WebSocket-Version: 13\r\n\r\n");
        EXPECT_EQ(peer.Recv(status.length()), status);
        std::lock_guard<std::mutex> guard(lock);
        EXPECT_EQ(address, peer.GetOwnAddress());
    }
    server.StopServer();
}

TEST_F(AddressSocketTest, IpcClientsHaveNoAddress) {
    const std::string path = "asock.address." + std::to_string(getpid()) + ".ipc";
    std::remove(path.c_str());
    AddressServer<asock::ASockIpcServer> server;
    ASSERT_TRUE(server.RunIpcServer(path.c_str())) << server.GetLastErrMsg();
    AskingClient<asock::ASockIpcClient> client;
    ASSERT_TRUE(client.InitIpcClient(path.c_str())) << client.GetLastErrMsg();
    EXPECT_EQ(client.Ask(), "none");
    client.Disconnect();
    EXPECT_TRUE(WaitFor([&] { return server.DisconnectedCnt() == 1; }));
    EXPECT_EQ(*server.GetDisconnected().begin(), "none");
    server.StopServer();
    std::remove(path.c_str());
}

} // namespace
