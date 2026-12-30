// Tests of SetTcpNoDelay(), SetKeepAlive(), SetSocketBufferSize(), SetSocketOption() and the
// functions that read the options. Everything uses the loopback address. TLS is tested in
// tls_test.cpp.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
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

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#endif

namespace {

using asock::Context;

const char* const IP = "127.0.0.1";
const int UNKNOWN_OPTION = 99999;
const size_t MAX_DATAGRAM_LEN = 1024;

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

// A port that nobody uses
int FreePort(int type = SOCK_STREAM) {
    const asock::SOCKET_T sock = socket(AF_INET, type, 0);
    asock::SocketAddress address;
    EXPECT_TRUE(asock::ParseIp(IP, 0, &address));
    EXPECT_EQ(bind(sock, (const asock::SOCKADDR*)&address, address.GetLen()), 0);
    socklen_t len = sizeof(address);
    getsockname(sock, (asock::SOCKADDR*)&address, &len);
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
    return ntohs(address.v4.sin_port);
}

////////////////////////////////////////////////////////////////////////////////
// Echoes every packet, and remembers the connections.
template <typename ServerT>
class EchoServer : public ServerT {
  public:
    ~EchoServer() override { this->StopServer(); }

    std::vector<uint64_t> GetIds() {
        std::lock_guard<std::mutex> guard(lock_);
        return ids_;
    }
    // Waits for the connection with this index : 0 is the first one.
    uint64_t WaitForId(size_t index = 0) {
        EXPECT_TRUE(WaitFor([&] { return GetIds().size() > index; }));
        return GetIds().size() > index ? GetIds()[index] : 0;
    }
    std::function<void(Context*)> on_data; // set it before the server is run

  private:
    void OnClientConnected(Context* ctx_ptr) override {
        std::lock_guard<std::mutex> guard(lock_);
        ids_.push_back(ctx_ptr->connection_id);
    }
    bool OnRecvedCompleteData(Context* ctx_ptr, const char* const data, size_t len) override {
        if (on_data) {
            on_data(ctx_ptr);
        }
        return this->SendData(ctx_ptr, data, len);
    }
    std::mutex            lock_;
    std::vector<uint64_t> ids_;
};

template <typename ClientT>
class EchoClient : public ClientT {
  public:
    ~EchoClient() override { this->Disconnect(); }

    bool Ask(const std::string& data = "hello") {
        const size_t old_cnt = recv_cnt_;
        return this->SendToServer(data.data(), data.length()) &&
               WaitFor([&] { return recv_cnt_ > old_cnt; });
    }

  private:
    bool OnRecvedCompleteData(Context*, const char* const, size_t) override {
        recv_cnt_++;
        return true;
    }
    std::atomic<size_t> recv_cnt_ {0};
};

using TcpServer = EchoServer<asock::ASockTcpServer>;
using TcpClient = EchoClient<asock::ASockTcpClient>;
using UdpServer = EchoServer<asock::ASockUdpServer>;
using UdpClient = EchoClient<asock::ASockUdpClient>;
using IpcServer = EchoServer<asock::ASockIpcServer>;
using IpcClient = EchoClient<asock::ASockIpcClient>;

////////////////////////////////////////////////////////////////////////////////
// The options of the connections, -1 : it can not be read
template <typename T>
int Get(TcpServer& server, uint64_t id, int level, int name) {
    T value;
    return server.GetSocketOptionById(id, level, name, &value) ? static_cast<int>(value) : -1;
}
template <typename T, typename ClientT>
int Get(ClientT& client, int level, int name) {
    T value;
    return client.GetSocketOption(level, name, &value) ? static_cast<int>(value) : -1;
}
bool IsNoDelay(TcpServer& server, uint64_t id) {
    return Get<bool>(server, id, IPPROTO_TCP, TCP_NODELAY) == 1;
}
bool IsNoDelay(TcpClient& client) {
    return Get<bool>(client, IPPROTO_TCP, TCP_NODELAY) == 1;
}

class SocketOptionTest : public ::testing::Test {
  protected:
#ifdef _WIN32
    void SetUp() override {
        WSADATA wsa_data;
        ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa_data), 0);
    }
    void TearDown() override { WSACleanup(); }
#endif
    static std::string IpcPath(const std::string& name) {
        const std::string path = "option_" + name + "_" + std::to_string(getpid()) + ".sock";
        std::remove(path.c_str());
        return path;
    }
};

////////////////////////////////////////////////////////////////////////////////
// TCP
////////////////////////////////////////////////////////////////////////////////
TEST_F(SocketOptionTest, ChangesNothingByDefault) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    const uint64_t id = server.WaitForId();
    EXPECT_FALSE(IsNoDelay(server, id));
    EXPECT_FALSE(IsNoDelay(client));
    EXPECT_EQ(Get<bool>(server, id, SOL_SOCKET, SO_KEEPALIVE), 1);
    EXPECT_EQ(Get<bool>(client, SOL_SOCKET, SO_KEEPALIVE), 0);
    EXPECT_TRUE(client.Ask());
}

TEST_F(SocketOptionTest, AppliesToConnectionsOfServerAndClient) {
    const int port = FreePort();
    TcpServer server;
    TcpClient client;
    for (asock::ASockOptionBase* options : {static_cast<asock::ASockOptionBase*>(&server),
                                            static_cast<asock::ASockOptionBase*>(&client)}) {
        EXPECT_TRUE(options->SetTcpNoDelay(true));
        EXPECT_TRUE(options->SetKeepAlive(33, 7, 4));
        EXPECT_TRUE(options->SetSocketBufferSize(50000, 60000));
    }
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    const uint64_t id = server.WaitForId();

    EXPECT_TRUE(IsNoDelay(server, id));
    EXPECT_TRUE(IsNoDelay(client));
    EXPECT_EQ(Get<bool>(server, id, SOL_SOCKET, SO_KEEPALIVE), 1);
    EXPECT_EQ(Get<bool>(client, SOL_SOCKET, SO_KEEPALIVE), 1);
    EXPECT_EQ(Get<int>(server, id, IPPROTO_TCP, asock::KEEP_ALIVE_IDLE_OPTION), 33);
    EXPECT_EQ(Get<int>(client, IPPROTO_TCP, asock::KEEP_ALIVE_IDLE_OPTION), 33);
    EXPECT_EQ(Get<int>(server, id, IPPROTO_TCP, asock::KEEP_ALIVE_INTERVAL_OPTION), 7);
    EXPECT_EQ(Get<int>(client, IPPROTO_TCP, asock::KEEP_ALIVE_INTERVAL_OPTION), 7);
    EXPECT_EQ(Get<int>(server, id, IPPROTO_TCP, asock::KEEP_ALIVE_COUNT_OPTION), 4);
    EXPECT_EQ(Get<int>(client, IPPROTO_TCP, asock::KEEP_ALIVE_COUNT_OPTION), 4);
    // Linux doubles them. The buffers are never smaller than requested, see net.core.rmem_max.
    EXPECT_GE(Get<int>(server, id, SOL_SOCKET, SO_SNDBUF), 50000);
    EXPECT_GE(Get<int>(client, SOL_SOCKET, SO_SNDBUF), 50000);
    EXPECT_GE(Get<int>(server, id, SOL_SOCKET, SO_RCVBUF), 60000);
    EXPECT_GE(Get<int>(client, SOL_SOCKET, SO_RCVBUF), 60000);
    EXPECT_TRUE(client.Ask(std::string(300000, 'x')));
}

TEST_F(SocketOptionTest, LeavesTheOtherBufferAsItIs) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.SetSocketBufferSize(0, 0));
    EXPECT_TRUE(client.SetSocketBufferSize(12345, 0));
    const int send_size = Get<int>(client, SOL_SOCKET, SO_SNDBUF);
    EXPECT_GE(send_size, 12345);
    EXPECT_TRUE(client.SetSocketBufferSize(0, 23456));
    EXPECT_EQ(Get<int>(client, SOL_SOCKET, SO_SNDBUF), send_size);
    EXPECT_GE(Get<int>(client, SOL_SOCKET, SO_RCVBUF), 23456);
    EXPECT_TRUE(client.Ask());
}

TEST_F(SocketOptionTest, RefusesInvalidValues) {
    TcpServer server;
    EXPECT_FALSE(server.SetKeepAlive(0, 5, 3));
    EXPECT_EQ(server.GetLastErrMsg(), "keep alive value is invalid");
    EXPECT_FALSE(server.SetKeepAlive(30, 0, 3));
    EXPECT_FALSE(server.SetKeepAlive(30, 5, 0));
    EXPECT_FALSE(server.SetKeepAlive(30, 5, -1));
    EXPECT_FALSE(server.SetSocketBufferSize(-1, 0));
    EXPECT_EQ(server.GetLastErrMsg(), "socket buffer size is invalid");
    EXPECT_FALSE(server.SetSocketBufferSize(0, -1));
    ASSERT_TRUE(server.RunTcpServer(IP, FreePort())) << server.GetLastErrMsg(); // none was kept
}

TEST_F(SocketOptionTest, ChangesAConnectedClientAtOnce) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.SetTcpNoDelay(true));
    EXPECT_TRUE(IsNoDelay(client));
    EXPECT_FALSE(IsNoDelay(server, server.WaitForId())); // it has its own setting

    // The options are kept for the next connection.
    client.Disconnect();
    bool value = false;
    EXPECT_FALSE(client.GetSocketOption(IPPROTO_TCP, TCP_NODELAY, &value));
    EXPECT_EQ(client.GetLastErrMsg(), "error [not connected]");
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_TRUE(IsNoDelay(client));

    // The last setting counts.
    client.Disconnect();
    EXPECT_TRUE(client.SetTcpNoDelay(true));
    EXPECT_TRUE(client.SetTcpNoDelay(false));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_FALSE(IsNoDelay(client));
    EXPECT_TRUE(client.Ask());
}

TEST_F(SocketOptionTest, ForgetsAnOptionThatAConnectedClientCanNotUse) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_FALSE(client.SetSocketOption(IPPROTO_TCP, UNKNOWN_OPTION, 1));
    EXPECT_NE(client.GetLastErrMsg().find("name 99999"), std::string::npos)
        << client.GetLastErrMsg();
    int value = 7;
    EXPECT_FALSE(client.GetSocketOption(IPPROTO_TCP, UNKNOWN_OPTION, &value));
    EXPECT_EQ(client.GetLastErrMsg().find("getsockopt error ["), 0u) << client.GetLastErrMsg();
    EXPECT_EQ(value, 7);
    EXPECT_TRUE(client.Ask());
    client.Disconnect();
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
}

TEST_F(SocketOptionTest, CanBeUsedWithinCallbacks) {
    const int port = FreePort();
    TcpServer server;
    std::atomic<int> ok_cnt {0};
    server.on_data = [&](Context* ctx_ptr) {
        const uint64_t id = ctx_ptr->connection_id;
        ok_cnt += server.SetSocketOptionById(id, IPPROTO_TCP, TCP_NODELAY, true) ? 1 : 0;
        ok_cnt += IsNoDelay(server, id) ? 1 : 0;
        ok_cnt += server.SetTcpNoDelay(true) ? 100 : 0; // only before the server is run
    };
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.Ask());
    EXPECT_EQ(ok_cnt, 2);
}

////////////////////////////////////////////////////////////////////////////////
// servers
////////////////////////////////////////////////////////////////////////////////
TEST_F(SocketOptionTest, ServerRefusesItWhileRunning) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    EXPECT_FALSE(server.SetTcpNoDelay(true));
    EXPECT_EQ(server.GetLastErrMsg(), "error [server is already running]");
    EXPECT_FALSE(server.SetKeepAlive(30, 5, 3));
    EXPECT_FALSE(server.SetSocketBufferSize(50000, 0));
    EXPECT_FALSE(server.SetSocketOption(IPPROTO_IP, IP_TTL, 33));
    server.StopServer();

    EXPECT_TRUE(server.SetTcpNoDelay(true));
    for (size_t run = 0; run < 2; run++) { // it is kept
        ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
        TcpClient client;
        ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
        EXPECT_TRUE(IsNoDelay(server, server.WaitForId(run)));
        client.Disconnect();
        server.StopServer();
    }
}

TEST_F(SocketOptionTest, ChangesOnlyOneConnection) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient first;
    ASSERT_TRUE(first.InitTcpClient(IP, port)) << first.GetLastErrMsg();
    const uint64_t first_id = server.WaitForId(0);
    TcpClient second;
    ASSERT_TRUE(second.InitTcpClient(IP, port)) << second.GetLastErrMsg();
    const uint64_t second_id = server.WaitForId(1);

    EXPECT_TRUE(server.SetSocketOptionById(second_id, IPPROTO_TCP, TCP_NODELAY, 1));
    EXPECT_FALSE(IsNoDelay(server, first_id));
    EXPECT_TRUE(IsNoDelay(server, second_id));
    EXPECT_FALSE(server.SetSocketOptionById(second_id, IPPROTO_TCP, UNKNOWN_OPTION, 1));
    EXPECT_NE(server.GetLastErrMsg().find("name 99999"), std::string::npos);
    int value = 7;
    EXPECT_FALSE(server.GetSocketOptionById(second_id, IPPROTO_TCP, UNKNOWN_OPTION, &value));
    EXPECT_EQ(server.GetLastErrMsg().find("getsockopt error ["), 0u);
    EXPECT_EQ(value, 7);
    EXPECT_TRUE(second.Ask());

    second.Disconnect();
    EXPECT_TRUE(WaitFor([&] { return server.GetCountOfClients() == 1; }));
    for (const uint64_t id : {second_id, second_id + 1000}) {
        EXPECT_FALSE(server.SetSocketOptionById(id, IPPROTO_TCP, TCP_NODELAY, true));
        EXPECT_EQ(server.GetLastErrMsg(), "error [not connected]");
        EXPECT_FALSE(server.GetSocketOptionById(id, IPPROTO_TCP, TCP_NODELAY, &value));
        EXPECT_EQ(server.GetLastErrMsg(), "error [not connected]");
    }
    EXPECT_TRUE(first.Ask());
}

// Connections are closed while another thread changes them.
TEST_F(SocketOptionTest, IsSafeWhileConnectionsAreClosed) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    std::atomic<bool> is_done {false};
    std::atomic<size_t> changed_cnt {0};
    std::thread changer([&] {
        while (!is_done) {
            for (const uint64_t id : server.GetIds()) {
                bool value = false;
                if (server.SetSocketOptionById(id, IPPROTO_TCP, TCP_NODELAY, true)) {
                    changed_cnt++;
                }
                server.GetSocketOptionById(id, IPPROTO_TCP, TCP_NODELAY, &value);
            }
        }
    });
    for (int i = 0; i < 100; i++) {
        TcpClient client;
        EXPECT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
        EXPECT_TRUE(client.Ask());
    }
    is_done = true;
    changer.join();
    EXPECT_GT(changed_cnt, 0u);
}

////////////////////////////////////////////////////////////////////////////////
// any option
////////////////////////////////////////////////////////////////////////////////
TEST_F(SocketOptionTest, SetsStructs) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    struct linger option = {};
    option.l_onoff = 1;
    option.l_linger = 7;
    EXPECT_TRUE(client.SetSocketOption(SOL_SOCKET, SO_LINGER, option));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    struct linger result = {};
    ASSERT_TRUE(client.GetSocketOption(SOL_SOCKET, SO_LINGER, &result)) << client.GetLastErrMsg();
    EXPECT_NE(result.l_onoff, 0);
    EXPECT_EQ(result.l_linger, 7);
    option.l_onoff = 0; // Disconnect() must not wait
    EXPECT_TRUE(client.SetSocketOption(SOL_SOCKET, SO_LINGER, option));
}

TEST_F(SocketOptionTest, ServerSetsItBeforeBind) {
    TcpServer server;
    const int port = FreePort();
#ifdef _WIN32
    // It can not be set any more after bind().
    EXPECT_TRUE(server.SetSocketOption(SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1));
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
#else
    // Several servers can use the same port only if all of them have set it before bind().
    TcpServer second;
    EXPECT_TRUE(server.SetSocketOption(SOL_SOCKET, SO_REUSEPORT, 1));
    EXPECT_TRUE(second.SetSocketOption(SOL_SOCKET, SO_REUSEPORT, 1));
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    EXPECT_TRUE(second.RunTcpServer(IP, port)) << second.GetLastErrMsg();
    TcpServer third;
    EXPECT_FALSE(third.RunTcpServer(IP, port));
#endif
}

TEST_F(SocketOptionTest, TellsWhichOptionIsRefused) {
    const int port = FreePort();
    TcpServer server;
    EXPECT_TRUE(server.SetSocketOption(IPPROTO_TCP, UNKNOWN_OPTION, 1));
    EXPECT_FALSE(server.RunTcpServer(IP, port));
    const std::string expected = "setsockopt error [level " + std::to_string(IPPROTO_TCP) +
                                 ", name 99999 : ";
    EXPECT_EQ(server.GetLastErrMsg().find(expected), 0u) << server.GetLastErrMsg();
    EXPECT_FALSE(server.IsServerRunning());

    TcpServer good_server;
    ASSERT_TRUE(good_server.RunTcpServer(IP, port)) << good_server.GetLastErrMsg();
    for (const char* host : {IP, "localhost"}) { // also if there are several addresses
        TcpClient client;
        EXPECT_TRUE(client.SetSocketOption(IPPROTO_TCP, UNKNOWN_OPTION, 1));
        EXPECT_FALSE(client.InitTcpClient(host, port));
        EXPECT_EQ(client.GetLastErrMsg().find(expected), 0u) << client.GetLastErrMsg();
        EXPECT_FALSE(client.IsConnected());
    }
}

////////////////////////////////////////////////////////////////////////////////
// UDP, IPC
////////////////////////////////////////////////////////////////////////////////
TEST_F(SocketOptionTest, Udp) {
    const int port = FreePort(SOCK_DGRAM);
    UdpServer server;
    std::atomic<int> recv_size {0};
    server.on_data = [&](Context* ctx_ptr) {
        int size = 0;
        EXPECT_TRUE(asock::GetOption(ctx_ptr->socket, SOL_SOCKET, SO_RCVBUF, &size));
        recv_size = size;
    };
    EXPECT_TRUE(server.SetSocketBufferSize(0, 150000));
    ASSERT_TRUE(server.RunUdpServer(IP, port, MAX_DATAGRAM_LEN)) << server.GetLastErrMsg();
    UdpClient client;
    EXPECT_TRUE(client.SetSocketBufferSize(100000, 0));
    ASSERT_TRUE(client.InitUdpClient(IP, port, MAX_DATAGRAM_LEN)) << client.GetLastErrMsg();
    EXPECT_GE(Get<int>(client, SOL_SOCKET, SO_SNDBUF), 100000);
    EXPECT_TRUE(client.Ask());
    EXPECT_GE(recv_size, 150000);

    UdpClient tcp_option_client;
    EXPECT_TRUE(tcp_option_client.SetTcpNoDelay(true));
    EXPECT_FALSE(tcp_option_client.InitUdpClient(IP, port, MAX_DATAGRAM_LEN));
    EXPECT_EQ(tcp_option_client.GetLastErrMsg().find("setsockopt error [TCP_NODELAY : "), 0u)
        << tcp_option_client.GetLastErrMsg();
    UdpServer tcp_option_server;
    EXPECT_TRUE(tcp_option_server.SetTcpNoDelay(true));
    EXPECT_FALSE(tcp_option_server.RunUdpServer(IP, FreePort(SOCK_DGRAM),
                                                MAX_DATAGRAM_LEN));
}

TEST_F(SocketOptionTest, Ipc) {
    const std::string path = IpcPath("size");
    IpcServer server;
    EXPECT_TRUE(server.SetSocketBufferSize(50000, 60000));
    ASSERT_TRUE(server.RunIpcServer(path.c_str())) << server.GetLastErrMsg();
    IpcClient client;
    EXPECT_TRUE(client.SetSocketBufferSize(40000, 0));
    ASSERT_TRUE(client.InitIpcClient(path.c_str())) << client.GetLastErrMsg();
    // Not the size of the system, which is larger on linux. There, the value is doubled.
    const int client_size = Get<int>(client, SOL_SOCKET, SO_SNDBUF);
    EXPECT_GE(client_size, 40000);
    EXPECT_LE(client_size, 80000);
    int server_size = 0;
    EXPECT_TRUE(server.GetSocketOptionById(server.WaitForId(), SOL_SOCKET, SO_SNDBUF,
                                           &server_size)) << server.GetLastErrMsg();
    EXPECT_GE(server_size, 50000);
    EXPECT_LE(server_size, 100000);
    EXPECT_TRUE(client.Ask(std::string(300000, 'x')));

    IpcClient tcp_option_client;
    EXPECT_TRUE(tcp_option_client.SetTcpNoDelay(true));
    EXPECT_FALSE(tcp_option_client.InitIpcClient(path.c_str()));
    EXPECT_EQ(tcp_option_client.GetLastErrMsg().find("setsockopt error [TCP_NODELAY : "), 0u)
        << tcp_option_client.GetLastErrMsg();
    IpcServer tcp_option_server;
    EXPECT_TRUE(tcp_option_server.SetTcpNoDelay(true));
    EXPECT_FALSE(tcp_option_server.RunIpcServer(IpcPath("tcp").c_str()));
}

} // namespace
