// Tests of SetAutoReconnect() and OnConnectedToServer(). Almost everything uses the loopback
// address. TLS is tested in tls_test.cpp.

#include <atomic>
#include <chrono>
#include <climits>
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

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#endif

namespace {

using asock::Context;
using Clock = std::chrono::steady_clock;

const char* const IP = "127.0.0.1";
const int LONG_WAIT_MS = 60000; // no test waits so long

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

long long ElapsedMs(const Clock::time_point& start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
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
// Echoes every packet, and remembers the connections and the first packet of each one.
template <typename ServerT>
class EchoServer : public ServerT {
  public:
    ~EchoServer() override { this->StopServer(); }

    std::vector<std::string> GetFirstPackets() {
        std::lock_guard<std::mutex> guard(lock_);
        std::vector<std::string> packets;
        for (const auto& item : first_packets_) {
            packets.push_back(item.second);
        }
        return packets;
    }
    uint64_t GetLastId() {
        std::lock_guard<std::mutex> guard(lock_);
        return last_id_;
    }
    std::atomic<int>  connected_cnt {0};
    std::atomic<bool> is_closing_at_once {false};

  private:
    void OnClientConnected(Context* ctx_ptr) override {
        if (is_closing_at_once) {
            this->DisconnectById(ctx_ptr->connection_id);
        }
        std::lock_guard<std::mutex> guard(lock_);
        last_id_ = ctx_ptr->connection_id;
        connected_cnt++;
    }
    bool OnRecvedCompleteData(Context* ctx_ptr, const char* const data, size_t len) override {
        {
            std::lock_guard<std::mutex> guard(lock_);
            first_packets_.insert(std::make_pair(ctx_ptr->connection_id, std::string(data, len)));
        }
        return this->SendData(ctx_ptr, data, len);
    }
    std::mutex                      lock_;
    std::map<uint64_t, std::string> first_packets_;
    uint64_t                        last_id_ {0};
};

// Remembers what has happened, in this order.
template <typename ClientT>
class TestClient : public ClientT {
  public:
    ~TestClient() override { this->Disconnect(); }

    bool Send(const std::string& data) {
        return this->SendToServer(data.data(), data.length());
    }
    // Sends it and waits for the echo.
    bool Ask(const std::string& data) {
        const int old_cnt = Count(data);
        return Send(data) && WaitFor([&] { return Count(data) > old_cnt; });
    }
    int Count(const std::string& event) {
        std::lock_guard<std::mutex> guard(lock_);
        int cnt = 0;
        for (const std::string& item : events_) {
            cnt += item == event ? 1 : 0;
        }
        return cnt;
    }
    std::vector<std::string> GetEvents() {
        std::lock_guard<std::mutex> guard(lock_);
        return events_;
    }
    bool WaitForConnections(int cnt) {
        return WaitFor([&] { return Count("connected") >= cnt && this->IsConnected(); });
    }
    std::function<void()> on_connected; // set them before connecting
    std::function<void()> on_disconnected;

  private:
    void Add(const std::string& event) {
        std::lock_guard<std::mutex> guard(lock_);
        events_.push_back(event);
    }
    void OnConnectedToServer() override {
        Add("connected");
        if (on_connected) {
            on_connected();
        }
    }
    void OnDisconnectedFromServer() override {
        Add("disconnected");
        if (on_disconnected) {
            on_disconnected();
        }
    }
    bool OnRecvedCompleteData(Context*, const char* const data, size_t len) override {
        Add(std::string(data, len));
        return true;
    }
    void OnFileSent(Context*, const asock::FileInfo&, bool is_ok) override {
        Add(is_ok ? "file sent" : "file failed");
    }
    std::mutex               lock_;
    std::vector<std::string> events_;
};

using TcpServer = EchoServer<asock::ASockTcpServer>;
using TcpClient = TestClient<asock::ASockTcpClient>;
using Events = std::vector<std::string>;

// Accepts connections without asock.
class Listener {
  public:
    explicit Listener(int port) {
        asock::SocketAddress address;
        EXPECT_TRUE(asock::ParseIp(IP, port, &address));
        sock_ = socket(AF_INET, SOCK_STREAM, 0);
        int on = 1;
        setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof(on));
        EXPECT_EQ(bind(sock_, (const asock::SOCKADDR*)&address, address.GetLen()), 0);
        EXPECT_EQ(listen(sock_, 5), 0);
    }
    ~Listener() { Close(sock_); }
    asock::SOCKET_T Accept() { return accept(sock_, nullptr, nullptr); }
    static void Close(asock::SOCKET_T sock) {
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
    }

  private:
    asock::SOCKET_T sock_;
};

////////////////////////////////////////////////////////////////////////////////
class ReconnectTest : public ::testing::Test {
  protected:
#ifdef _WIN32
    void SetUp() override {
        WSADATA wsa_data;
        ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa_data), 0);
    }
    void TearDown() override { WSACleanup(); }
#endif
    static std::string TempPath(const std::string& name) {
        const std::string path = "reconnect_" + name + "_" + std::to_string(getpid());
        std::remove(path.c_str());
        return path;
    }
};

////////////////////////////////////////////////////////////////////////////////
// The time between two tries
////////////////////////////////////////////////////////////////////////////////
TEST_F(ReconnectTest, WaitsTwiceAsLongAfterEveryTry) {
    asock::ReconnectWait wait;
    EXPECT_FALSE(wait.IsUsed());
    ASSERT_TRUE(wait.SetRange(1000, 30000));
    EXPECT_TRUE(wait.IsUsed());
    for (int round = 0; round < 100; round++) {
        for (const int expected : {1000, 2000, 4000, 8000, 16000, 30000, 30000, 30000}) {
            const int wait_ms = wait.TakeNextWaitMs();
            EXPECT_LE(wait_ms, expected);
            EXPECT_GE(wait_ms, expected * 3 / 4);
        }
        wait.Reset();
    }
}

TEST_F(ReconnectTest, WaitingTimesVary) {
    std::set<int> times;
    for (int i = 0; i < 200; i++) {
        asock::ReconnectWait wait;
        ASSERT_TRUE(wait.SetRange(1000, 30000));
        times.insert(wait.TakeNextWaitMs() / 25); // 750 ~ 1000 : 11 groups
    }
    EXPECT_GE(times.size(), 10u);
}

TEST_F(ReconnectTest, WaitingTimesHaveNoOverflow) {
    asock::ReconnectWait wait;
    ASSERT_TRUE(wait.SetRange(1, INT_MAX));
    for (int i = 0; i < 100; i++) {
        EXPECT_GT(wait.TakeNextWaitMs(), 0);
    }
    EXPECT_GE(wait.TakeNextWaitMs(), INT_MAX / 4 * 3);
    ASSERT_TRUE(wait.SetRange(1, 1));
    for (int i = 0; i < 10; i++) {
        EXPECT_EQ(wait.TakeNextWaitMs(), 1);
    }
}

TEST_F(ReconnectTest, OnlyALongConnectionResetsTheWaitingTime) {
    asock::ReconnectWait wait;
    ASSERT_TRUE(wait.SetRange(1000, 30000));
    wait.TakeNextWaitMs();
    wait.TakeNextWaitMs(); // the next one is 4 seconds
    wait.OnConnectionLost(std::chrono::milliseconds(3999));
    EXPECT_GE(wait.TakeNextWaitMs(), 3000);
    wait.OnConnectionLost(std::chrono::seconds(8));
    EXPECT_LE(wait.TakeNextWaitMs(), 1000);
}

TEST_F(ReconnectTest, RefusesWrongValues) {
    TcpClient client;
    for (const auto& range : std::vector<std::pair<int, int>>{{0, 1000}, {-1, 1000}, {1000, 999},
                                                              {1, 0}}) {
        EXPECT_FALSE(client.SetAutoReconnect(range.first, range.second));
        EXPECT_EQ(client.GetLastErrMsg(), "reconnect wait time is invalid");
    }
    EXPECT_FALSE(client.SetCbOnConnectedToServer(nullptr));
    EXPECT_EQ(client.GetLastErrMsg(), "callback is null");
    EXPECT_TRUE(client.SetAutoReconnect());
    EXPECT_TRUE(client.SetAutoReconnect(1, 1));
}

////////////////////////////////////////////////////////////////////////////////
// OnConnectedToServer()
////////////////////////////////////////////////////////////////////////////////
TEST_F(ReconnectTest, FirstConnectionInvokesTheCallback) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    std::thread::id callback_thread;
    bool is_login_sent = false;
    client.on_connected = [&] {
        callback_thread = std::this_thread::get_id();
        EXPECT_TRUE(client.IsConnected());
        EXPECT_TRUE(client.InitTcpClient(IP, static_cast<unsigned short>(port))); // no effect
        is_login_sent = client.Send("login");
    };
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_TRUE(is_login_sent); // InitTcpClient() has waited for the callback
    EXPECT_NE(callback_thread, std::this_thread::get_id());
    EXPECT_TRUE(client.IsConnected());
    EXPECT_TRUE(client.Ask("hello"));
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "login", "hello"}));
    EXPECT_EQ(server.connected_cnt, 1);
}

TEST_F(ReconnectTest, CallbackOfCompositionUsage) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    std::atomic<int> connected_cnt {0};
    asock::ASockTcpClient client;
    ASSERT_TRUE(client.SetCbOnConnectedToServer([&] { connected_cnt++; }));
    ASSERT_TRUE(client.SetCbOnRecvedCompletePacket([](Context*, const char*, size_t) {
        return true;
    }));
    ASSERT_TRUE(client.SetAutoReconnect(1, 20));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_EQ(connected_cnt, 1);
    server.StopServer();
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    EXPECT_TRUE(WaitFor([&] { return connected_cnt == 2 && client.IsConnected(); }));
    client.Disconnect();
}

TEST_F(ReconnectTest, DisconnectInTheFirstCallback) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.SetAutoReconnect(1, 10));
    bool is_first = true;
    client.on_connected = [&] {
        if (is_first) {
            client.Disconnect();
            EXPECT_FALSE(client.IsConnected());
        }
    };
    EXPECT_FALSE(client.InitTcpClient(IP, port));
    EXPECT_EQ(client.GetLastErrMsg(), "connect error [Disconnect() was called]");
    EXPECT_FALSE(client.IsConnected());
    EXPECT_EQ(client.GetEvents(), (Events{"connected"}));
    is_first = false;
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg(); // usable again
    EXPECT_TRUE(client.Ask("hello"));
}

////////////////////////////////////////////////////////////////////////////////
// Connecting again
////////////////////////////////////////////////////////////////////////////////
TEST_F(ReconnectTest, OffByDefault) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    server.StopServer();
    ASSERT_TRUE(WaitFor([&] { return client.Count("disconnected") == 1; }));
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    SleepMs(300);
    EXPECT_FALSE(client.IsConnected());
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "disconnected"}));
}

TEST_F(ReconnectTest, ServerIsRestarted) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    client.on_connected = [&] { EXPECT_TRUE(client.Send("login")); };
    client.on_disconnected = [&] {
        EXPECT_FALSE(client.IsConnected());
        EXPECT_FALSE(client.InitTcpClient(IP, static_cast<unsigned short>(port)));
        EXPECT_EQ(client.GetLastErrMsg(), "error : can not reconnect within a callback");
    };
    ASSERT_TRUE(client.SetAutoReconnect(10, 50));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.Ask("first"));
    server.StopServer();
    ASSERT_TRUE(WaitFor([&] { return client.Count("disconnected") == 1; }));
    SleepMs(200); // some tries fail
    EXPECT_FALSE(client.IsConnected());
    EXPECT_FALSE(client.Send("lost"));
    EXPECT_EQ(client.GetPendingSendSize(), 0u);
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    ASSERT_TRUE(client.WaitForConnections(2));
    EXPECT_TRUE(client.Ask("second"));
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "login", "first", "disconnected",
                                          "connected", "login", "second"}));
    EXPECT_EQ(server.GetFirstPackets(), (Events{"login", "login"}));
    EXPECT_EQ(server.connected_cnt, 2);
}

// The first connection is the task of the user.
TEST_F(ReconnectTest, FirstConnectionIsNotTriedAgain) {
    const int port = FreePort();
    TcpClient client;
    ASSERT_TRUE(client.SetAutoReconnect(1, 10));
    EXPECT_FALSE(client.InitTcpClient(IP, port, 3));
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    SleepMs(200);
    EXPECT_EQ(server.connected_cnt, 0);
    EXPECT_TRUE(client.GetEvents().empty());
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.Ask("hello"));
}

// Other threads send all the time : the login must be the first packet of every connection.
TEST_F(ReconnectTest, LoginIsAlwaysTheFirstPacket) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    client.on_connected = [&] {
        SleepMs(10); // the others have enough time to be faster
        EXPECT_TRUE(client.Send("login"));
    };
    ASSERT_TRUE(client.SetAutoReconnect(1, 10));
    std::atomic<bool> is_stop {false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 3; i++) {
        threads.emplace_back([&] {
            while (!is_stop) {
                client.Send("other");
                client.GetSocket();
                client.IsConnected();
                std::this_thread::yield();
            }
        });
    }
    EXPECT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    const int connection_cnt = 15;
    for (int i = 1; i < connection_cnt; i++) {
        EXPECT_TRUE(client.WaitForConnections(i));
        EXPECT_TRUE(client.Ask("question " + std::to_string(i)));
        EXPECT_TRUE(server.DisconnectById(server.GetLastId()));
        EXPECT_TRUE(WaitFor([&] { return client.Count("disconnected") >= i; }));
    }
    EXPECT_TRUE(client.WaitForConnections(connection_cnt));
    EXPECT_TRUE(client.Ask("end"));
    is_stop = true;
    for (std::thread& thread : threads) {
        thread.join();
    }
    client.Disconnect();
    EXPECT_EQ(client.Count("connected"), connection_cnt);
    EXPECT_EQ(client.Count("disconnected"), connection_cnt - 1);
    const Events packets = server.GetFirstPackets();
    EXPECT_EQ(packets, Events(connection_cnt, "login"));
}

// A server that closes every connection at once must not be asked all the time.
TEST_F(ReconnectTest, WaitsLongerIfTheServerClosesAtOnce) {
    const int port = FreePort();
    TcpServer server;
    server.is_closing_at_once = true;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.SetAutoReconnect(20, LONG_WAIT_MS));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    SleepMs(800); // at least 15 + 30 + 60 + 120 + 240 + 480 ms for 6 tries
    EXPECT_GE(server.connected_cnt, 2);
    EXPECT_LE(server.connected_cnt, 6);
    client.Disconnect();
}

// The beginning of a packet belongs to the former connection.
TEST_F(ReconnectTest, HalfAPacketIsForgotten) {
    const int port = FreePort();
    Listener listener(port);
    TcpClient client;
    client.SetRawMode(true);
    ASSERT_TRUE(client.SetPacketDelimiter("\r\n"));
    ASSERT_TRUE(client.SetAutoReconnect(1, 10));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    asock::SOCKET_T peer = listener.Accept();
    EXPECT_EQ(send(peer, "one\r\nhalf", 9, 0), 9);
    EXPECT_TRUE(WaitFor([&] { return client.Count("one") == 1; }));
    SleepMs(20);
    Listener::Close(peer);
    peer = listener.Accept();
    EXPECT_EQ(send(peer, "two\r\n", 5, 0), 5);
    EXPECT_TRUE(WaitFor([&] { return client.Count("two") == 1; }));
    client.Disconnect();
    Listener::Close(peer);
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "one", "disconnected", "connected", "two"}));
}

TEST_F(ReconnectTest, SocketOptionsAreAppliedToEveryConnection) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.SetTcpNoDelay(true));
    ASSERT_TRUE(client.SetAutoReconnect(10, 50));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    bool is_keep_alive = true;
    EXPECT_TRUE(client.GetSocketOption(SOL_SOCKET, SO_KEEPALIVE, &is_keep_alive));
    EXPECT_FALSE(is_keep_alive);
    server.StopServer();
    ASSERT_TRUE(WaitFor([&] { return client.Count("disconnected") == 1; }));
    ASSERT_TRUE(client.SetSocketOption(SOL_SOCKET, SO_KEEPALIVE, true)); // while it is trying
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    ASSERT_TRUE(client.WaitForConnections(2));
    bool is_no_delay = false;
    EXPECT_TRUE(client.GetSocketOption(IPPROTO_TCP, TCP_NODELAY, &is_no_delay));
    EXPECT_TRUE(is_no_delay);
    EXPECT_TRUE(client.GetSocketOption(SOL_SOCKET, SO_KEEPALIVE, &is_keep_alive));
    EXPECT_TRUE(is_keep_alive);
}

// An option that is set at any moment of connecting must be set on the new connection.
TEST_F(ReconnectTest, SocketOptionsAreSetWhileConnecting) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.SetAutoReconnect(1, 1));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    for (int i = 1; i <= 30; i++) {
        ASSERT_TRUE(client.WaitForConnections(i));
        ASSERT_TRUE(WaitFor([&] { return server.connected_cnt == i; }));
        const bool is_on = i % 2 == 0;
        ASSERT_TRUE(server.DisconnectById(server.GetLastId()));
        std::this_thread::sleep_for(std::chrono::microseconds(i * 100));
        ASSERT_TRUE(client.SetTcpNoDelay(is_on)) << client.GetLastErrMsg();
        ASSERT_TRUE(client.WaitForConnections(i + 1));
        bool value = !is_on;
        ASSERT_TRUE(client.GetSocketOption(IPPROTO_TCP, TCP_NODELAY, &value));
        ASSERT_EQ(value, is_on) << i;
    }
}

TEST_F(ReconnectTest, FilesAreSentOnTheNewConnection) {
    const std::string path = TempPath("file");
    std::ofstream(path, std::ios::binary) << std::string(20 * 1000 * 1000, 'f');
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.SetAutoReconnect(10, 50));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    ASSERT_TRUE(client.SendFileToServer(path)) << client.GetLastErrMsg();
    server.StopServer();
    ASSERT_TRUE(WaitFor([&] { return client.Count("disconnected") == 1; }));
    EXPECT_FALSE(client.SendFileToServer(path));
    EXPECT_EQ(client.GetLastErrMsg(), "send error [not connected]");
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    ASSERT_TRUE(client.WaitForConnections(2));
    // This server refuses files : an answer arrives for each one.
    ASSERT_TRUE(client.SendFileToServer(path)) << client.GetLastErrMsg();
    EXPECT_TRUE(WaitFor([&] {
        return client.Count("file sent") + client.Count("file failed") == 2;
    }));
    EXPECT_TRUE(client.Ask("hello"));
    client.Disconnect();
    std::remove(path.c_str());
}

////////////////////////////////////////////////////////////////////////////////
// Disconnect() stops everything
////////////////////////////////////////////////////////////////////////////////
TEST_F(ReconnectTest, DisconnectWhileWaiting) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.SetAutoReconnect(LONG_WAIT_MS, LONG_WAIT_MS));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    ASSERT_TRUE(WaitFor([&] { return server.connected_cnt == 1; }));
    ASSERT_TRUE(server.DisconnectById(server.GetLastId()));
    ASSERT_TRUE(WaitFor([&] { return client.Count("disconnected") == 1; }));
    SleepMs(50);
    const Clock::time_point start = Clock::now();
    client.Disconnect();
    EXPECT_LT(ElapsedMs(start), 1000);
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg(); // usable again
    EXPECT_TRUE(client.Ask("hello"));
}

TEST_F(ReconnectTest, DestroyedWhileWaiting) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    const Clock::time_point start = Clock::now();
    {
        TcpClient client;
        ASSERT_TRUE(client.SetAutoReconnect(LONG_WAIT_MS, LONG_WAIT_MS));
        ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
        server.StopServer();
        ASSERT_TRUE(WaitFor([&] { return client.Count("disconnected") == 1; }));
    }
    EXPECT_LT(ElapsedMs(start), 5000);
}

// 192.0.2.1 : an address for documentation, nobody answers. Without a network it fails at once.
TEST_F(ReconnectTest, DisconnectWhileTheFirstConnectionIsTried) {
    TcpClient client;
    std::atomic<bool> is_ok {true};
    const Clock::time_point start = Clock::now();
    std::thread connector([&] { is_ok = client.InitTcpClient("192.0.2.1", 81, 60); });
    SleepMs(200);
    client.Disconnect();
    connector.join();
    EXPECT_FALSE(is_ok);
    EXPECT_LT(ElapsedMs(start), 5000);
    EXPECT_FALSE(client.IsConnected());
}

TEST_F(ReconnectTest, DisconnectInTheDisconnectedCallback) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    client.on_disconnected = [&] { client.Disconnect(); };
    ASSERT_TRUE(client.SetAutoReconnect(1, 10));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    ASSERT_TRUE(WaitFor([&] { return server.connected_cnt == 1; }));
    ASSERT_TRUE(server.DisconnectById(server.GetLastId()));
    ASSERT_TRUE(WaitFor([&] { return client.Count("disconnected") == 1; }));
    SleepMs(200);
    EXPECT_EQ(server.connected_cnt, 1);
    EXPECT_FALSE(client.IsConnected());
}

TEST_F(ReconnectTest, DisconnectInTheConnectedCallback) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    client.on_connected = [&] {
        if (client.Count("connected") == 2) {
            client.Disconnect();
        }
    };
    ASSERT_TRUE(client.SetAutoReconnect(1, 10));
    ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
    ASSERT_TRUE(WaitFor([&] { return server.connected_cnt == 1; }));
    ASSERT_TRUE(server.DisconnectById(server.GetLastId()));
    ASSERT_TRUE(WaitFor([&] { return client.Count("connected") == 2; }));
    SleepMs(200);
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "disconnected", "connected"}));
    EXPECT_EQ(server.connected_cnt, 2);
    EXPECT_FALSE(client.IsConnected());
}

// At any moment, by several threads
TEST_F(ReconnectTest, DisconnectAtAnyMoment) {
    const int port = FreePort();
    TcpServer server;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.SetAutoReconnect(1, 2));
    for (int i = 0; i < 100; i++) {
        ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
        const int old_cnt = server.connected_cnt;
        ASSERT_TRUE(WaitFor([&] { return server.connected_cnt >= old_cnt; }));
        server.DisconnectById(server.GetLastId());
        std::this_thread::sleep_for(std::chrono::microseconds(i * 50));
        std::thread other([&] { client.Disconnect(); });
        client.Disconnect();
        other.join();
        ASSERT_FALSE(client.IsConnected());
        ASSERT_FALSE(client.Send("closed"));
    }
    const int connected_cnt = client.Count("connected");
    SleepMs(100);
    EXPECT_EQ(client.Count("connected"), connected_cnt); // nobody connects any more
}

// If the client overlooks Disconnect() while the connection is being established, this hangs.
TEST_F(ReconnectTest, DisconnectWhenTheConnectionIsEstablished) {
    const int port = FreePort();
    TcpServer server;
    server.is_closing_at_once = true;
    ASSERT_TRUE(server.RunTcpServer(IP, port)) << server.GetLastErrMsg();
    for (int i = 0; i < 300; i++) {
        std::atomic<bool> is_lost {false};
        TcpClient client;
        client.on_disconnected = [&] { is_lost = true; };
        ASSERT_TRUE(client.SetAutoReconnect(1, 1));
        ASSERT_TRUE(client.InitTcpClient(IP, port)) << client.GetLastErrMsg();
        while (!is_lost) {
            std::this_thread::yield();
        }
        server.is_closing_at_once = false; // the next connection stays
        // After 1 ms, the client connects again.
        const Clock::time_point end = Clock::now() + std::chrono::microseconds(1000 + i * 2);
        while (Clock::now() < end) {
        }
        client.Disconnect();
        ASSERT_FALSE(client.IsConnected());
        server.is_closing_at_once = true;
    }
}

// The user does not want to wait, or the server has another address now.
TEST_F(ReconnectTest, InitTcpClientWhileWaiting) {
    const int first_port = FreePort();
    TcpServer first;
    ASSERT_TRUE(first.RunTcpServer(IP, first_port)) << first.GetLastErrMsg();
    TcpClient client;
    ASSERT_TRUE(client.SetAutoReconnect(LONG_WAIT_MS, LONG_WAIT_MS));
    ASSERT_TRUE(client.InitTcpClient(IP, first_port)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.Ask("first"));
    first.StopServer();
    ASSERT_TRUE(WaitFor([&] { return client.Count("disconnected") == 1; }));
    const int second_port = FreePort();
    TcpServer second;
    ASSERT_TRUE(second.RunTcpServer(IP, second_port)) << second.GetLastErrMsg();
    ASSERT_TRUE(client.InitTcpClient(IP, second_port)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.Ask("second"));
    EXPECT_EQ(client.GetEvents(),
              (Events{"connected", "first", "disconnected", "connected", "second"}));
}

////////////////////////////////////////////////////////////////////////////////
// IPC, UDP
////////////////////////////////////////////////////////////////////////////////
TEST_F(ReconnectTest, Ipc) {
    const std::string path = TempPath("ipc");
    EchoServer<asock::ASockIpcServer> server;
    ASSERT_TRUE(server.RunIpcServer(path.c_str())) << server.GetLastErrMsg();
    TestClient<asock::ASockIpcClient> client;
    client.on_connected = [&] { EXPECT_TRUE(client.Send("login")); };
    ASSERT_TRUE(client.SetAutoReconnect(5, 20));
    ASSERT_TRUE(client.InitIpcClient(path.c_str())) << client.GetLastErrMsg();
    for (int i = 1; i <= 3; i++) {
        EXPECT_TRUE(client.Ask("hello"));
        server.StopServer();
        ASSERT_TRUE(WaitFor([&] { return client.Count("disconnected") == i; }));
        SleepMs(50); // some tries fail
        ASSERT_TRUE(server.RunIpcServer(path.c_str())) << server.GetLastErrMsg();
        ASSERT_TRUE(client.WaitForConnections(i + 1));
    }
    EXPECT_TRUE(client.Ask("hello"));
    EXPECT_EQ(server.GetFirstPackets(), Events(4, "login"));
    client.Disconnect();
    server.StopServer();
}

// UDP has no connection.
TEST_F(ReconnectTest, UdpHasNoConnectedCallback) {
    const int port = FreePort(SOCK_DGRAM);
    EchoServer<asock::ASockUdpServer> server;
    ASSERT_TRUE(server.RunUdpServer(IP, port, 1024)) << server.GetLastErrMsg();
    TestClient<asock::ASockUdpClient> client;
    ASSERT_TRUE(client.SetAutoReconnect(1, 10));
    ASSERT_TRUE(client.InitUdpClient(IP, port, 1024)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.Ask("hello"));
    EXPECT_EQ(client.GetEvents(), (Events{"hello"}));
}

} // namespace
