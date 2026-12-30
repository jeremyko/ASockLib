// Tests of the WebSocket client. WebSocketClientFormatTest : without sockets.
// WebSocketClientTest : ASockWebSocketClient with ASockWebSocketServer, and with FakeServer, which
// sends every byte itself, so it can violate the protocol too. The TLS version is tested in
// tls_test.cpp.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <gtest/gtest.h>
#define ASOCK_CHECK_SENDDATA 1 // check it in release builds too
#include "asock/asock_websocket_client.hpp"
#include "asock/asock_websocket_server.hpp"

namespace {

using asock::ASockWebSocketClient;
using asock::ASockWebSocketServer;
using asock::Context;
using asock::WebSocketRequest;
using Clock = std::chrono::steady_clock;
using Events = std::vector<std::string>;

const char* const LOCAL_IP = "127.0.0.1";

enum Opcode { CONTINUATION = 0, TEXT = 1, BINARY = 2, CLOSE = 8, PING = 9, PONG = 10 };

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

void CloseSocket(asock::SOCKET_T sock) {
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
}

// A listening socket on a port that nobody uses
asock::SOCKET_T Listen(int* port) {
    const asock::SOCKET_T sock = socket(AF_INET, SOCK_STREAM, 0);
    asock::SocketAddress address;
    EXPECT_TRUE(asock::ParseIp(LOCAL_IP, 0, &address));
    EXPECT_EQ(bind(sock, (const asock::SOCKADDR*)&address, address.GetLen()), 0);
    EXPECT_EQ(listen(sock, 5), 0);
    socklen_t len = sizeof(address);
    getsockname(sock, (asock::SOCKADDR*)&address, &len);
    *port = ntohs(address.v4.sin_port);
    return sock;
}
int FreePort() {
    int port = 0;
    CloseSocket(Listen(&port));
    return port;
}

std::string MakePattern(size_t len) {
    std::string data(len, '\0');
    for (size_t i = 0; i < len; i++) {
        data[i] = static_cast<char>('a' + i % 23);
    }
    return data;
}

std::string Bytes(std::initializer_list<int> values) {
    std::string bytes;
    for (const int value : values) {
        bytes += static_cast<char>(value);
    }
    return bytes;
}

// A frame of a server
std::string MakeFrame(int opcode, const std::string& payload, bool is_last = true) {
    std::string frame = Bytes({(is_last ? 0x80 : 0) | opcode});
    const size_t len = payload.length();
    const int field_size = len < 126 ? 0 : (len <= 0xFFFF ? 2 : 8);
    frame += static_cast<char>(field_size == 0 ? static_cast<int>(len) :
                                                 (field_size == 2 ? 126 : 127));
    for (int i = field_size - 1; i >= 0; i--) {
        frame += static_cast<char>((static_cast<uint64_t>(len) >> (i * 8)) & 0xFF);
    }
    return frame + payload;
}
std::string CodeBytes(int code) {
    return Bytes({code >> 8, code & 0xFF});
}

////////////////////////////////////////////////////////////////////////////////
// One connection of FakeServer
class Connection {
  public:
    explicit Connection(asock::SOCKET_T sock) : sock_(sock) {
#ifdef _WIN32
        const DWORD timeout = 5000;
#else
        struct timeval timeout;
        timeout.tv_sec = 5;
        timeout.tv_usec = 0;
#endif
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
    }
    ~Connection() { Close(); }
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    void Close() {
        if (is_open_) {
            CloseSocket(sock_);
        }
        is_open_ = false;
    }
    void Send(const std::string& data) {
        for (size_t pos = 0; pos < data.length(); ) {
#ifdef MSG_NOSIGNAL
            const int flags = MSG_NOSIGNAL;
#else
            const int flags = 0;
#endif
            const auto sent_len = send(sock_, data.data() + pos,
                                       static_cast<int>(data.length() - pos), flags);
            if (sent_len <= 0) {
                return; // the client has closed the connection
            }
            pos += static_cast<size_t>(sent_len);
        }
    }
    // The request of the client. Empty : it did not come
    std::string ReadRequest() {
        while (received_.find("\r\n\r\n") == std::string::npos) {
            if (!Recv()) {
                return "";
            }
        }
        const size_t end = received_.find("\r\n\r\n") + 4;
        const std::string request = received_.substr(0, end);
        received_.erase(0, end);
        return request;
    }
    static std::string GetHeader(const std::string& request, const std::string& name) {
        const size_t begin = request.find("\r\n" + name + ": ");
        if (begin == std::string::npos) {
            return "";
        }
        const size_t value = begin + name.length() + 4;
        return request.substr(value, request.find("\r\n", value) - value);
    }
    // The valid response to this request
    static std::string MakeResponse(const std::string& request,
                                    const std::string& more_headers = "") {
        return "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Accept: " +
               asock::GetWebSocketAcceptKey(GetHeader(request, "Sec-WebSocket-Key")) + "\r\n" +
               more_headers + "\r\n";
    }
    // Reads the request and accepts it. returns the request
    std::string Accept(const std::string& more_headers = "") {
        const std::string request = ReadRequest();
        Send(MakeResponse(request, more_headers));
        return request;
    }
    // Reads one frame. returns -1 if it does not come. The client must use a mask.
    int ReadFrame(std::string* payload, std::string* mask = nullptr) {
        payload->clear();
        if (!Fill(2)) {
            return -1;
        }
        const int first = static_cast<unsigned char>(received_[0]);
        const int second = static_cast<unsigned char>(received_[1]);
        EXPECT_EQ(first & 0xF0, 0x80);
        EXPECT_EQ(second & 0x80, 0x80);
        size_t len = static_cast<size_t>(second & 0x7F);
        const size_t field_size = len == 127 ? 8 : (len == 126 ? 2 : 0);
        if (!Fill(2 + field_size)) {
            return -1;
        }
        if (field_size > 0) {
            len = 0;
            for (size_t i = 0; i < field_size; i++) {
                len = (len << 8) | static_cast<unsigned char>(received_[2 + i]);
            }
            EXPECT_GE(len, field_size == 2 ? 126u : 0x10000u);
        }
        const size_t header_len = 2 + field_size + 4;
        if (!Fill(header_len + len)) {
            return -1;
        }
        const std::string key = received_.substr(header_len - 4, 4);
        *payload = received_.substr(header_len, len);
        for (size_t i = 0; i < len; i++) {
            (*payload)[i] = static_cast<char>((*payload)[i] ^ key[i % 4]);
        }
        if (mask != nullptr) {
            *mask = key;
        }
        received_.erase(0, header_len + len);
        return first & 0x0F;
    }
    // Is this the next frame?
    void Expect(int opcode, const std::string& payload) {
        std::string received;
        EXPECT_EQ(ReadFrame(&received), opcode);
        EXPECT_EQ(received.length(), payload.length());
        EXPECT_TRUE(received == payload);
    }
    // The client sends nothing more, and closes the connection.
    bool IsClosed() {
        return received_.empty() && !Recv() && is_end_;
    }

  private:
    bool Recv() {
        std::vector<char> buffer(64 * 1024);
        const auto len = recv(sock_, buffer.data(), static_cast<int>(buffer.size()), 0);
        is_end_ = len == 0;
        if (len <= 0) {
            return false;
        }
        received_.append(buffer.data(), static_cast<size_t>(len));
        return true;
    }
    bool Fill(size_t len) {
        while (received_.length() < len) {
            if (!Recv()) {
                return false;
            }
        }
        return true;
    }
    asock::SOCKET_T sock_;
    bool            is_open_ {true};
    bool            is_end_ {false};
    std::string     received_;
};

// Accepts one connection after the other. The first one is given to the first handler, and so on.
class FakeServer {
  public:
    using Handler = std::function<void(Connection&)>;

    explicit FakeServer(std::vector<Handler> handlers) : handlers_(std::move(handlers)) {
        listener_ = Listen(&port_);
        thread_ = std::thread([this] {
            for (const Handler& handler : handlers_) {
                Connection connection(accept(listener_, nullptr, nullptr));
                if (is_stopping_) {
                    return;
                }
                handler(connection);
                finished_cnt_++;
            }
        });
    }
    // Waits until every handler has returned.
    ~FakeServer() {
        if (!WaitFor([this] { return finished_cnt_ == handlers_.size(); }, 8000)) {
            ADD_FAILURE() << "only " << finished_cnt_ << " connections";
            is_stopping_ = true;
            const asock::SOCKET_T sock = socket(AF_INET, SOCK_STREAM, 0);
            asock::SocketAddress address;
            asock::ParseIp(LOCAL_IP, port_, &address);
            connect(sock, (const asock::SOCKADDR*)&address, address.GetLen());
            thread_.join();
            CloseSocket(sock);
        } else {
            thread_.join();
        }
        CloseSocket(listener_);
    }
    std::string GetUrl(const std::string& path = "/") const {
        return "ws://127.0.0.1:" + std::to_string(port_) + path;
    }

  private:
    std::vector<Handler> handlers_;
    asock::SOCKET_T      listener_;
    int                  port_ {0};
    std::atomic<bool>    is_stopping_ {false};
    std::atomic<size_t>  finished_cnt_ {0};
    std::thread          thread_;
};

////////////////////////////////////////////////////////////////////////////////
// Sends every message back.
class EchoServer : public ASockWebSocketServer {
  public:
    ~EchoServer() override { StopServer(); }

    bool Run() {
        const int port = FreePort();
        url = "ws://127.0.0.1:" + std::to_string(port);
        return RunWebSocketServer(LOCAL_IP, port);
    }
    std::string           url;
    std::atomic<int>      disconnected_cnt {0};
    std::atomic<int>      message_cnt {0};
    std::atomic<int>      pong_cnt {0};
    std::atomic<uint64_t> last_id {0};
    std::function<bool(Context*, const WebSocketRequest&)> on_request;
    std::function<void(Context*, const std::string&)> on_message; // instead of the echo

  private:
    bool OnWebSocketRequest(Context* ctx_ptr, const WebSocketRequest& request) override {
        return on_request == nullptr || on_request(ctx_ptr, request);
    }
    void OnClientConnected(Context* ctx_ptr) override { last_id = ctx_ptr->connection_id; }
    void OnClientDisconnected(Context*) override { disconnected_cnt++; }
    void OnRecvedPong(Context*) override { pong_cnt++; }
    bool OnRecvedCompleteData(Context* ctx_ptr, const char* const data, size_t len) override {
        message_cnt++;
        if (on_message != nullptr) {
            on_message(ctx_ptr, std::string(data, len));
            return true;
        }
        return IsTextMessage(ctx_ptr) ? SendText(ctx_ptr, data, len) :
                                        SendBinary(ctx_ptr, data, len);
    }
};

// Remembers what has happened, in this order. "text:..." and "binary:..." are messages.
class TestClient : public ASockWebSocketClient {
  public:
    ~TestClient() override { Disconnect(); }

    bool SendText(const std::string& text) {
        return SendTextToServer(text.data(), text.length());
    }
    bool SendBinary(const std::string& data) {
        return SendBinaryToServer(data.data(), data.length());
    }
    Events GetEvents() {
        std::lock_guard<std::mutex> guard(lock_);
        return events_;
    }
    int Count(const std::string& event) {
        const Events events = GetEvents();
        return static_cast<int>(std::count(events.begin(), events.end(), event));
    }
    bool WaitForEvent(const std::string& event, int cnt = 1) {
        return WaitFor([&] { return Count(event) >= cnt; });
    }
    Events GetErrors() {
        std::lock_guard<std::mutex> guard(lock_);
        return errors_;
    }
    void SetCloseTimeout(int secs) { close_timeout_secs_ = secs; }

    std::function<void()> on_connected; // set them before connecting
    std::function<void()> on_disconnected;
    std::function<void(const std::string&)> on_message;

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
    bool OnRecvedCompleteData(Context* ctx_ptr, const char* const data, size_t len) override {
        const std::string message(data, len);
        Add((IsTextMessage(ctx_ptr) ? "text:" : "binary:") + message);
        if (on_message) {
            on_message(message);
        }
        return true;
    }
    void OnRecvedPong() override { Add("pong"); }
    void OnSendReady(Context*) override { Add("send ready"); }
    void OnError(const asock::ErrorInfo& error) override {
        std::lock_guard<std::mutex> guard(lock_);
        errors_.push_back(error.msg);
    }
    std::mutex lock_;
    Events     events_;
    Events     errors_;
};

class WebSocketClientTest : public ::testing::Test {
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
// without sockets
////////////////////////////////////////////////////////////////////////////////
TEST(WebSocketClientFormatTest, Url) {
    struct {
        const char* url;
        bool        is_tls;
        const char* host;
        int         port;
        const char* path;
        const char* host_header;
    } const cases[] = {
        {"ws://example.com", false, "example.com", 80, "/", "example.com"},
        {"ws://example.com/", false, "example.com", 80, "/", "example.com"},
        {"ws://example.com:80/a", false, "example.com", 80, "/a", "example.com"},
        {"ws://example.com:9990/a/b?c=d&e=/?", false, "example.com", 9990, "/a/b?c=d&e=/?",
         "example.com:9990"},
        {"ws://example.com?token=1:2", false, "example.com", 80, "/?token=1:2", "example.com"},
        {"ws://example.com:/x", false, "example.com", 80, "/x", "example.com"},
        {"WSS://Example.com", true, "Example.com", 443, "/", "Example.com"},
        {"wss://example.com:80", true, "example.com", 80, "/", "example.com:80"},
        {"ws://example.com:443", false, "example.com", 443, "/", "example.com:443"},
        {"ws://10.0.0.1:65535", false, "10.0.0.1", 65535, "/", "10.0.0.1:65535"},
        {"ws://[::1]", false, "::1", 80, "/", "[::1]"},
        {"wss://[2001:db8::5]:9990/x", true, "2001:db8::5", 9990, "/x", "[2001:db8::5]:9990"},
        {"ws://[fe80::1%25eth0]:9990", false, "fe80::1%eth0", 9990, "/", "[fe80::1]:9990"},
        {"ws://[fe80::1%eth0]", false, "fe80::1%eth0", 80, "/", "[fe80::1]"},
    };
    for (const auto& item : cases) {
        asock::WebSocketUrl url;
        ASSERT_TRUE(url.Parse(item.url)) << item.url;
        EXPECT_EQ(url.is_tls, item.is_tls) << item.url;
        EXPECT_EQ(url.host, item.host) << item.url;
        EXPECT_EQ(url.port, item.port) << item.url;
        EXPECT_EQ(url.path, item.path) << item.url;
        EXPECT_EQ(url.GetHostHeader(), item.host_header) << item.url;
    }
    for (const char* invalid : {"", "ws", "ws:", "ws:/", "ws://", "ws:///path", "ws://:9990",
                                "example.com", "example.com:9990", "http://example.com",
                                "//example.com", "ws://a b", "ws://a/b c", "ws://a/b\r\nX: y",
                                "ws://a/#x", "ws://user@a", "ws://user:pw@a:80/", "ws://a:0",
                                "ws://a:65536", "ws://a:-1", "ws://a:+1", "ws://a:80x",
                                "ws://a:999999999999", "ws://a:b", "ws://[::1", "ws://[]",
                                "ws://[::1]9990", "ws://::1", "ws://[::1]:x", "ws://a/\xC3\xA4",
                                "ws://[u@::1]"}) {
        asock::WebSocketUrl url;
        EXPECT_FALSE(url.Parse(invalid)) << invalid;
    }
}

TEST(WebSocketClientFormatTest, MaskedFrame) {
    // The example of RFC 6455 5.7
    const unsigned char mask[] = {0x37, 0xFA, 0x21, 0x3D};
    EXPECT_EQ(asock::BuildWebSocketFrame(asock::WEBSOCKET_TEXT, "Hello", 5, mask),
              Bytes({0x81, 0x85, 0x37, 0xFA, 0x21, 0x3D, 0x7F, 0x9F, 0x4D, 0x51, 0x58}));
    EXPECT_EQ(asock::BuildWebSocketFrame(asock::WEBSOCKET_PING, nullptr, 0, mask),
              Bytes({0x89, 0x80, 0x37, 0xFA, 0x21, 0x3D}));
    for (const size_t len : {1u, 3u, 7u, 8u, 9u, 125u, 126u, 127u, 65535u, 65536u, 65543u}) {
        const std::string data = MakePattern(len);
        const std::string frame =
            asock::BuildWebSocketFrame(asock::WEBSOCKET_BINARY, data.data(), len, mask);
        const size_t field_size = len < 126 ? 0 : (len <= 0xFFFF ? 2 : 8);
        ASSERT_EQ(frame.length(), 2 + field_size + 4 + len);
        asock::WebSocketReader reader; // the one of a server
        size_t used_len = 0;
        ASSERT_EQ(reader.Read(frame.data(), frame.length(), len, &used_len),
                  asock::WEBSOCKET_EVENT_MESSAGE);
        EXPECT_EQ(used_len, frame.length());
        EXPECT_TRUE(reader.GetMessageData() == data) << len;
    }
}

// The frames of a server have no mask. The headers may be cut anywhere.
TEST(WebSocketClientFormatTest, ReaderAnyPieces) {
    const std::string big = MakePattern(70000);
    const std::string data = MakeFrame(TEXT, "") + MakeFrame(TEXT, "a") +
        MakeFrame(TEXT, "Hel", false) + MakeFrame(PING, "p") + MakeFrame(CONTINUATION, "lo") +
        MakeFrame(PONG, "") + MakeFrame(BINARY, big.substr(0, 126)) + MakeFrame(BINARY, big) +
        MakeFrame(BINARY, "", false) + MakeFrame(CONTINUATION, "") +
        MakeFrame(CLOSE, CodeBytes(1001) + "bye");
    const Events expected = {"text:", "text:a", "ping:p", "text:Hello", "pong:",
                             "binary:" + big.substr(0, 126), "binary:" + big, "binary:",
                             "close:1001 bye"};
    for (const size_t piece_len : {1u, 2u, 3u, 5u, 11u, 1000u, 100000u}) {
        asock::WebSocketReader reader(false);
        Events events;
        for (size_t begin = 0; begin < data.length(); begin += piece_len) {
            const std::string piece = data.substr(begin, piece_len);
            for (size_t pos = 0; pos < piece.length(); ) {
                size_t used_len = 0;
                switch (reader.Read(&piece[pos], piece.length() - pos, 100000, &used_len)) {
                case asock::WEBSOCKET_EVENT_MESSAGE :
                    events.push_back((reader.IsText() ? "text:" : "binary:") +
                                     reader.GetMessageData());
                    break;
                case asock::WEBSOCKET_EVENT_PING :
                    events.push_back("ping:" + reader.GetControlData());
                    break;
                case asock::WEBSOCKET_EVENT_PONG :
                    events.push_back("pong:" + reader.GetControlData());
                    break;
                case asock::WEBSOCKET_EVENT_CLOSE :
                    events.push_back("close:" + std::to_string(reader.GetCloseCode()) + " " +
                                     reader.GetCloseReason());
                    break;
                case asock::WEBSOCKET_EVENT_FAILED :
                    FAIL() << piece_len;
                    break;
                default :
                    break;
                }
                ASSERT_GE(used_len, 1u);
                pos += used_len;
            }
        }
        EXPECT_TRUE(events == expected) << piece_len;
    }
}

TEST(WebSocketClientFormatTest, Response) {
    const std::string valid = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                              "Connection: Upgrade\r\nSec-WebSocket-Accept: KEY\r\n";
    const auto parse = [](const std::string& head, std::string* protocol = nullptr) {
        asock::WebSocketResponse response;
        const std::string error = response.Parse(head, "KEY", {"mqtt", "chat"});
        if (protocol != nullptr) {
            *protocol = response.protocol;
        }
        return error;
    };
    std::string protocol = "x";
    EXPECT_EQ(parse(valid, &protocol), "");
    EXPECT_EQ(protocol, "");
    EXPECT_EQ(parse(valid + "Sec-WebSocket-Protocol: chat\r\n", &protocol), "");
    EXPECT_EQ(protocol, "chat");
    EXPECT_EQ(parse("HTTP/1.1 101\r\nupgrade: WebSocket\r\nCONNECTION: keep-alive, upgrade\r\n"
                    "sec-websocket-accept:KEY  \r\nServer: x\r\n"), "");

    const std::string no_websocket = "the response is not from a WebSocket server";
    const std::string no_http = "the response is not HTTP";
    const std::pair<std::string, std::string> invalid[] = {
        {"HTTP/1.1 401 Unauthorized\r\nX: y\r\n", "HTTP/1.1 401 Unauthorized"},
        {"HTTP/1.0 400 Bad Request\r\n", "HTTP/1.0 400 Bad Request"},
        {"HTTP/1.0 101 Switching Protocols\r\n", "HTTP/1.0 101 Switching Protocols"},
        {"HTTP/1.1 1010 x\r\n", "HTTP/1.1 1010 x"},
        {"HTTP/1.1 200 OK\r\n" + valid.substr(valid.find("Upgrade")), "HTTP/1.1 200 OK"},
        {"HTTP/1.1 500 " + std::string(1000, 'x') + "\r\n",
         "HTTP/1.1 500 " + std::string(187, 'x')},
        {"SSH-2.0-x\r\n", no_http},
        {"\r\n", no_http},
        {"HTTP/1.1 101 a\x1b[31m\r\n", no_http},
        {valid + "X: a\nb\r\n", no_http},
        {valid + "no colon\r\n", "a header of the response is invalid"},
        {"HTTP/1.1 101 x\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: KEY\r\n", no_websocket},
        {"HTTP/1.1 101 x\r\nUpgrade: websocket\r\nSec-WebSocket-Accept: KEY\r\n", no_websocket},
        {"HTTP/1.1 101 x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n", no_websocket},
        {"HTTP/1.1 101 x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
         "Sec-WebSocket-Accept: key\r\n", no_websocket},
        {valid + "Sec-WebSocket-Extensions: permessage-deflate\r\n",
         "the server uses an extension that was not offered"},
        {valid + "Sec-WebSocket-Protocol: other\r\n",
         "the server uses a protocol that was not offered"},
        {valid + "Sec-WebSocket-Protocol: mqtt, chat\r\n",
         "the server uses a protocol that was not offered"},
    };
    for (const auto& item : invalid) {
        EXPECT_EQ(parse(item.first), item.second) << item.first;
    }
}

////////////////////////////////////////////////////////////////////////////////
// with ASockWebSocketServer
////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketClientTest, EchoManySizes) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.IsConnected());
    Events expected = {"connected"};
    for (const size_t len : {0u, 1u, 125u, 126u, 127u, 1000u, 65535u, 65536u, 300000u, 3000000u}) {
        const std::string data = MakePattern(len);
        ASSERT_TRUE(client.SendText(data)) << client.GetLastErrMsg();
        ASSERT_TRUE(client.SendBinary(data + '\xFF')) << client.GetLastErrMsg();
        expected.push_back("text:" + data);
        expected.push_back("binary:" + data + '\xFF');
    }
    EXPECT_TRUE(WaitFor([&] { return client.GetEvents().size() >= expected.size(); }));
    EXPECT_TRUE(client.GetEvents() == expected);
    EXPECT_EQ(client.GetErrors(), Events());
}

TEST_F(WebSocketClientTest, Request) {
    EchoServer server;
    std::mutex lock;
    std::vector<WebSocketRequest> requests;
    server.on_request = [&](Context*, const WebSocketRequest& request) {
        std::lock_guard<std::mutex> guard(lock);
        requests.push_back(request);
        return true;
    };
    ASSERT_TRUE(server.SetWebSocketProtocols({"chat"}));
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    EXPECT_TRUE(client.SetWebSocketHeader("Authorization", "Bearer old"));
    EXPECT_TRUE(client.SetWebSocketHeader("AUTHORIZATION", "Bearer new"));
    EXPECT_TRUE(client.SetWebSocketHeader("X-Removed", "1"));
    EXPECT_TRUE(client.SetWebSocketHeader("x-removed", ""));
    EXPECT_TRUE(client.SetWebSocketProtocols({"mqtt", "chat"}));
    std::string protocol_in_callback;
    client.on_connected = [&] { protocol_in_callback = client.GetWebSocketProtocol(); };
    for (int i = 0; i < 2; i++) {
        ASSERT_TRUE(client.InitWebSocketClient(server.url + "/room?id=1")) <<
            client.GetLastErrMsg();
        EXPECT_EQ(protocol_in_callback, "chat");
        client.Disconnect();
    }
    std::lock_guard<std::mutex> guard(lock);
    ASSERT_EQ(requests.size(), 2u);
    for (const WebSocketRequest& request : requests) {
        EXPECT_EQ(request.path, "/room?id=1");
        EXPECT_EQ("ws://" + request.GetHeader("Host"), server.url);
        EXPECT_EQ(request.GetHeader("Authorization"), "Bearer new");
        EXPECT_EQ(request.GetHeader("X-Removed"), "");
        EXPECT_EQ(request.GetHeader("Sec-WebSocket-Protocol"), "mqtt, chat");
        EXPECT_EQ(request.GetHeader("Origin"), "");
    }
    EXPECT_NE(requests[0].GetHeader("Sec-WebSocket-Key"),
              requests[1].GetHeader("Sec-WebSocket-Key"));
}

TEST_F(WebSocketClientTest, WrongSettings) {
    TestClient client;
    for (const char* name : {"", "a b", "a:", "a\r\n", "Host", "upgrade", "Connection",
                             "Sec-WebSocket-Key", "sec-websocket-protocol", "Content-Length",
                             "Transfer-Encoding"}) {
        EXPECT_FALSE(client.SetWebSocketHeader(name, "x")) << name;
    }
    for (const char* value : {"a\r\nX: y", "a\n", "\r", "\x01", "a\x7F"}) {
        EXPECT_FALSE(client.SetWebSocketHeader("Cookie", value)) << value;
    }
    EXPECT_FALSE(client.SetWebSocketProtocols({"chat", "a,b"}));
    EXPECT_FALSE(client.SetCbOnRecvedPong(nullptr));
    EXPECT_FALSE(client.SetAutoPing(-1));
    EXPECT_FALSE(client.SetMaxPacketLen(0));
    EXPECT_FALSE(client.SetMaxPacketLen(asock::MAX_PROTOCOL_DATA_LEN - 13));
    EXPECT_TRUE(client.SetMaxPacketLen(asock::MAX_PROTOCOL_DATA_LEN - 14));
    EXPECT_FALSE(client.InitWebSocketClient("http://127.0.0.1"));
    EXPECT_NE(client.GetLastErrMsg().find("the url is invalid"), std::string::npos);
    EXPECT_FALSE(client.InitWebSocketClient("wss://127.0.0.1"));
    EXPECT_NE(client.GetLastErrMsg().find("use ASockTlsWebSocketClient"), std::string::npos);

    // not connected
    EXPECT_FALSE(client.SendText("x"));
    EXPECT_EQ(client.GetLastErrMsg(), "not connected");
    EXPECT_FALSE(client.SendPingToServer());
    EXPECT_FALSE(client.CloseWebSocket());
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1006);
    const std::string url = "ws://127.0.0.1:" + std::to_string(FreePort());
    EXPECT_FALSE(client.InitWebSocketClient(url, 5));
    EXPECT_EQ(client.GetEvents(), Events());
}

// What OnConnectedToServer() sends is the first that the server gets.
TEST_F(WebSocketClientTest, LoginInConnectedCallback) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    client.on_connected = [&] {
        EXPECT_TRUE(client.IsConnected());
        EXPECT_TRUE(client.InitWebSocketClient(server.url)); // no effect
        bool is_other_thread_ok = true;
        std::thread([&] { is_other_thread_ok = client.SendText("too early"); }).join();
        EXPECT_FALSE(is_other_thread_ok);
        EXPECT_TRUE(client.SendText("login"));
    };
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.SendText("hello"));
    EXPECT_TRUE(client.WaitForEvent("text:hello"));
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "text:login", "text:hello"}));
}

TEST_F(WebSocketClientTest, CompositionUsage) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    ASockWebSocketClient client;
    std::atomic<int> connected_cnt {0}, disconnected_cnt {0}, pong_cnt {0}, message_cnt {0};
    ASSERT_TRUE(client.SetCbOnConnectedToServer([&] { connected_cnt++; }));
    ASSERT_TRUE(client.SetCbOnDisconnectedFromServer([&] { disconnected_cnt++; }));
    ASSERT_TRUE(client.SetCbOnRecvedPong([&] { pong_cnt++; }));
    ASSERT_TRUE(client.SetCbOnRecvedCompletePacket([&](Context* ctx_ptr, const char* data,
                                                       size_t len) {
        EXPECT_TRUE(client.IsTextMessage(ctx_ptr));
        EXPECT_EQ(std::string(data, len), "hello");
        message_cnt++;
        return true;
    }));
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    EXPECT_EQ(connected_cnt, 1);
    EXPECT_TRUE(client.SendTextToServer("hello", 5));
    EXPECT_TRUE(client.SendPingToServer());
    EXPECT_TRUE(WaitFor([&] { return message_cnt == 1 && pong_cnt == 1; }));
    server.StopServer();
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }));
    EXPECT_FALSE(client.IsConnected());
}

TEST_F(WebSocketClientTest, SendFromThreads) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    client.SetMaxPendingSendSize(0);
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    const int thread_cnt = 4;
    const int message_cnt = 300;
    std::vector<std::thread> threads;
    for (int t = 0; t < thread_cnt; t++) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < message_cnt; i++) {
                const std::string text = std::to_string(t) + "," + std::to_string(i) + "," +
                                         MakePattern(static_cast<size_t>(i * 7 % 2000));
                EXPECT_TRUE(client.SendText(text)) << client.GetLastErrMsg();
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    EXPECT_TRUE(WaitFor([&] {
        return client.GetEvents().size() == 1 + thread_cnt * message_cnt; }));
    // every thread : in the right order and complete
    std::vector<int> next(thread_cnt, 0);
    for (const std::string& event : client.GetEvents()) {
        if (event == "connected") {
            continue;
        }
        const int t = event[5] - '0';
        ASSERT_TRUE(t >= 0 && t < thread_cnt);
        const int i = next[static_cast<size_t>(t)]++;
        ASSERT_EQ(event, "text:" + std::to_string(t) + "," + std::to_string(i) + "," +
                         MakePattern(static_cast<size_t>(i * 7 % 2000)));
    }
}

TEST_F(WebSocketClientTest, SendBatching) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    client.SetSendBatching(true);
    client.on_connected = [&] {
        for (int i = 0; i < 100; i++) {
            EXPECT_TRUE(client.SendText(std::to_string(i)));
        }
    };
    client.on_message = [&](const std::string& message) {
        if (message.length() < 3) {
            EXPECT_TRUE(client.SendText("again " + message));
        } else if (message == "again 99") {
            EXPECT_TRUE(client.CloseWebSocket()); // the last one of a batch
        }
    };
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_EQ(client.GetEvents().size(), 202u);
    EXPECT_EQ(server.message_cnt, 200);
}

TEST_F(WebSocketClientTest, InvalidMessages) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    ASSERT_TRUE(client.SetMaxPacketLen(10));
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    EXPECT_FALSE(client.SendText("\xFF"));
    EXPECT_EQ(client.GetLastErrMsg(), "send error [the text is not valid UTF-8]");
    EXPECT_FALSE(client.SendText(MakePattern(11)));
    EXPECT_FALSE(client.SendBinary(MakePattern(11)));
    EXPECT_FALSE(client.SendTextToServer(nullptr, 1));
    EXPECT_FALSE(client.CloseWebSocket(1005));
    EXPECT_FALSE(client.CloseWebSocket(1000, std::string(124, 'x')));
    EXPECT_FALSE(client.CloseWebSocket(1000, "\xFF"));
    EXPECT_TRUE(client.SendBinary("\xFF"));
    EXPECT_TRUE(client.SendText(MakePattern(10)));
    EXPECT_TRUE(client.WaitForEvent("text:" + MakePattern(10)));
    EXPECT_EQ(server.message_cnt, 2);
    // The server sends more than 10 bytes.
    const std::string text = MakePattern(11);
    EXPECT_TRUE(server.SendTextById(server.last_id, text.data(), text.length()));
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_EQ(client.GetErrors(), Events{"websocket error [closed with code 1009]"});
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1006);
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 1; }));
}

////////////////////////////////////////////////////////////////////////////////
// The handshake
////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketClientTest, ServerRefuses) {
    const std::pair<std::string, std::string> cases[] = {
        {"HTTP/1.1 401 Unauthorized\r\nContent-Length: 2\r\n\r\nno", "HTTP/1.1 401 Unauthorized"},
        {"HTTP/1.1 301 Moved Permanently\r\nLocation: /x\r\n\r\n",
         "HTTP/1.1 301 Moved Permanently"},
        {"HTTP/1.1 101 x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
         "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n",
         "the response is not from a WebSocket server"},
        {"220 mail\r\n\r\n", "the response is not HTTP"},
        {std::string(20000, 'x'), "the response is too large"},
    };
    for (const auto& item : cases) {
        const std::string& response = item.first;
        FakeServer server({[&](Connection& connection) {
            connection.ReadRequest();
            connection.Send(response);
            std::string payload;
            EXPECT_EQ(connection.ReadFrame(&payload), -1); // nothing more arrives
        }});
        TestClient client;
        ASSERT_TRUE(client.SetAutoReconnect(1, 1)); // not for the first connection
        EXPECT_FALSE(client.InitWebSocketClient(server.GetUrl()));
        EXPECT_EQ(client.GetLastErrMsg(), "websocket handshake error [" + item.second + "]");
        EXPECT_FALSE(client.IsConnected());
        EXPECT_FALSE(client.SendText("x"));
        SleepMs(20);
        EXPECT_EQ(client.GetEvents(), Events());
        EXPECT_EQ(client.GetErrors(), Events()); // the return value has told it
    }
}

TEST_F(WebSocketClientTest, ServerClosesDuringHandshake) {
    for (const std::string response : {"", "HTTP/1.1 101 Switch"}) {
        FakeServer server({[&](Connection& connection) {
            connection.ReadRequest();
            connection.Send(response);
        }});
        TestClient client;
        EXPECT_FALSE(client.InitWebSocketClient(server.GetUrl()));
        EXPECT_EQ(client.GetLastErrMsg(),
                  "websocket handshake error [disconnected by the server]");
        EXPECT_EQ(client.GetEvents(), Events());
    }
}

TEST_F(WebSocketClientTest, HandshakeTimeout) {
    FakeServer server({[](Connection& connection) {
        connection.ReadRequest();
        connection.Send("HTTP/1.1 101 Switching");
        EXPECT_TRUE(connection.IsClosed());
    }});
    TestClient client;
    const Clock::time_point start = Clock::now();
    EXPECT_FALSE(client.InitWebSocketClient(server.GetUrl(), 1));
    EXPECT_GE(ElapsedMs(start), 900);
    EXPECT_LT(ElapsedMs(start), 3000);
    EXPECT_EQ(client.GetLastErrMsg(), "websocket handshake timeout");
}

TEST_F(WebSocketClientTest, DisconnectDuringHandshake) {
    TestClient client;
    FakeServer server({[&](Connection& connection) {
        connection.ReadRequest();
        std::thread thread([&] { client.Disconnect(); });
        EXPECT_TRUE(connection.IsClosed()); // no close frame
        thread.join();
    }});
    const Clock::time_point start = Clock::now();
    EXPECT_FALSE(client.InitWebSocketClient(server.GetUrl(), 30));
    EXPECT_LT(ElapsedMs(start), 3000);
    EXPECT_EQ(client.GetLastErrMsg(), "connect error [Disconnect() was called]");
    EXPECT_EQ(client.GetEvents(), Events());
}

TEST_F(WebSocketClientTest, ResponseAnyPieces) {
    for (const size_t piece_len : {1u, 2u, 7u, 60u}) {
        FakeServer server({[&](Connection& connection) {
            const std::string request = connection.ReadRequest();
            const std::string data = Connection::MakeResponse(request, "X: y\r\n") +
                                     MakeFrame(TEXT, "hello");
            for (size_t pos = 0; pos < data.length(); pos += piece_len) {
                connection.Send(data.substr(pos, piece_len));
                if (pos % 16 == 0) {
                    SleepMs(1);
                }
            }
            connection.Expect(TEXT, "bye");
        }});
        TestClient client;
        ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
        EXPECT_TRUE(client.WaitForEvent("text:hello"));
        EXPECT_TRUE(client.SendText("bye"));
        client.WaitForEvent("disconnected");
    }
}

// Messages arrive together with the response. Their callbacks come after OnConnectedToServer(),
// and InitWebSocketClient() does not wait for them.
TEST_F(WebSocketClientTest, MessagesFollowTheResponse) {
    FakeServer server({[](Connection& connection) {
        const std::string request = connection.ReadRequest();
        connection.Send(Connection::MakeResponse(request) + MakeFrame(TEXT, "first") +
                        MakeFrame(BINARY, "second") + MakeFrame(CLOSE, CodeBytes(1000)));
        connection.Expect(TEXT, "login");
        connection.Expect(CLOSE, CodeBytes(1000));
    }});
    TestClient client;
    std::atomic<bool> is_init_finished {false};
    client.on_connected = [&] {
        SleepMs(50);
        EXPECT_TRUE(client.SendText("login"));
    };
    client.on_message = [&](const std::string&) {
        EXPECT_TRUE(WaitFor([&] { return is_init_finished.load(); }, 3000));
    };
    EXPECT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    is_init_finished = true;
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_EQ(client.GetEvents(),
              (Events{"connected", "text:first", "binary:second", "disconnected"}));
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1000);
}

// The connection is lost at once, but it existed.
TEST_F(WebSocketClientTest, ServerClosesAfterTheResponse) {
    FakeServer server({[](Connection& connection) { connection.Accept(); }});
    TestClient client;
    client.on_connected = [] { SleepMs(50); }; // the end arrives meanwhile
    EXPECT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "disconnected"}));
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1006);
}

TEST_F(WebSocketClientTest, DisconnectInConnectedCallback) {
    FakeServer server({[](Connection& connection) {
        connection.Accept();
        connection.Expect(CLOSE, CodeBytes(1000));
        EXPECT_TRUE(connection.IsClosed());
    }});
    TestClient client;
    client.on_connected = [&] { client.Disconnect(); };
    EXPECT_FALSE(client.InitWebSocketClient(server.GetUrl()));
    EXPECT_EQ(client.GetEvents(), Events{"connected"});
}

////////////////////////////////////////////////////////////////////////////////
// Frames
////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketClientTest, FragmentsAndPings) {
    FakeServer server({[](Connection& connection) {
        connection.Accept();
        connection.Send(MakeFrame(TEXT, "a\xC3", false) + MakeFrame(PING, "123") +
                        MakeFrame(CONTINUATION, "", false) + MakeFrame(PING, "") +
                        MakeFrame(PONG, "nobody asked") + MakeFrame(CONTINUATION, "\xA4z"));
        connection.Expect(PONG, "123");
        connection.Expect(PONG, "");
        connection.Expect(PING, "");
        connection.Expect(TEXT, "end");
    }});
    TestClient client;
    client.on_message = [&](const std::string&) {
        EXPECT_TRUE(client.SendPingToServer());
        EXPECT_TRUE(client.SendText("end"));
    };
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "pong", "text:a\xC3\xA4z", "disconnected"}));
}

TEST_F(WebSocketClientTest, EveryFrameHasAnotherMask) {
    const int cnt = 200;
    std::set<std::string> masks;
    std::mutex lock;
    FakeServer server({[&](Connection& connection) {
        std::lock_guard<std::mutex> guard(lock);
        connection.Accept();
        for (int i = 0; i < cnt; i++) {
            std::string payload;
            std::string mask;
            ASSERT_EQ(connection.ReadFrame(&payload, &mask), static_cast<int>(TEXT));
            ASSERT_EQ(payload, "same text");
            masks.insert(mask);
        }
    }});
    TestClient client;
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    for (int i = 0; i < cnt; i++) {
        ASSERT_TRUE(client.SendText("same text"));
    }
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    std::lock_guard<std::mutex> guard(lock);
    EXPECT_EQ(masks.size(), static_cast<size_t>(cnt));
}

TEST_F(WebSocketClientTest, ProtocolViolations) {
    const std::string masked = Bytes({0x81, 0x85, 0x37, 0xFA, 0x21, 0x3D, 0x7F, 0x9F, 0x4D, 0x51,
                                      0x58});
    const std::pair<std::string, int> cases[] = {
        {masked, 1002},
        {Bytes({0xC1, 0x00}), 1002}, // needs an extension
        {Bytes({0x83, 0x00}), 1002}, // unknown opcode
        {Bytes({0x81, 0x7E, 0x00, 0x05}) + "Hello", 1002}, // not the shortest length
        {MakeFrame(CONTINUATION, "x"), 1002},
        {MakeFrame(TEXT, "x", false) + MakeFrame(TEXT, "y"), 1002},
        {MakeFrame(PING, "x", false), 1002},
        {MakeFrame(PING, std::string(126, 'x')), 1002},
        {MakeFrame(CLOSE, "x"), 1002},
        {MakeFrame(CLOSE, CodeBytes(1005)), 1002},
        {MakeFrame(TEXT, "\xFF"), 1007},
        {MakeFrame(TEXT, "\xC3"), 1007},
        {MakeFrame(CLOSE, CodeBytes(1000) + "\xFF"), 1007},
        {Bytes({0x82, 0x7F, 0x00, 0x00, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}), 1009},
    };
    for (const auto& item : cases) {
        FakeServer server({[&](Connection& connection) {
            connection.Accept();
            connection.Send(item.first + MakeFrame(TEXT, "after it"));
            connection.Expect(CLOSE, CodeBytes(item.second));
        }});
        TestClient client;
        ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
        EXPECT_TRUE(client.WaitForEvent("disconnected"));
        EXPECT_EQ(client.GetEvents(), (Events{"connected", "disconnected"}));
        EXPECT_EQ(client.GetErrors(), Events{"websocket error [closed with code " +
                                             std::to_string(item.second) + "]"});
        EXPECT_EQ(client.GetWebSocketCloseCode(), 1006);
        EXPECT_FALSE(client.SendText("x"));
    }
}

TEST_F(WebSocketClientTest, SlowServer) {
    std::atomic<bool> is_reading {false};
    std::atomic<int> accepted_cnt {0};
    const std::string message = MakePattern(100000);
    FakeServer server({[&](Connection& connection) {
        connection.Accept();
        EXPECT_TRUE(WaitFor([&] { return is_reading.load(); }));
        for (int i = 0; i < accepted_cnt; i++) {
            std::string payload;
            ASSERT_EQ(connection.ReadFrame(&payload), static_cast<int>(BINARY));
            ASSERT_TRUE(payload == message);
        }
        connection.Expect(TEXT, "end");
    }});
    TestClient client;
    client.SetMaxPendingSendSize(1000000);
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    while (client.SendBinary(message)) {
        accepted_cnt++;
        ASSERT_LT(accepted_cnt, 10000);
    }
    EXPECT_EQ(client.GetLastErrMsg(), "send error [too much data is waiting to be sent]");
    EXPECT_GT(client.GetPendingSendSize(), 0u);
    is_reading = true;
    EXPECT_TRUE(client.WaitForEvent("send ready"));
    EXPECT_TRUE(client.SendText("end"));
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
}

////////////////////////////////////////////////////////////////////////////////
// Closing
////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketClientTest, ServerCloses) {
    struct {
        std::string payload; // of the close frame
        int         code;
        std::string reason;
    } const cases[] = {
        {CodeBytes(1000), 1000, ""},
        {CodeBytes(4001) + "token \xC3\xA4", 4001, "token \xC3\xA4"},
        {"", 1005, ""},
    };
    for (const auto& item : cases) {
        FakeServer server({[&](Connection& connection) {
            connection.Accept();
            connection.Send(MakeFrame(CLOSE, item.payload) + MakeFrame(TEXT, "after it"));
            connection.Expect(CLOSE, item.payload.substr(0, 2)); // the same code
        }});
        TestClient client;
        std::atomic<int> code_in_callback {0};
        client.on_disconnected = [&] { code_in_callback = client.GetWebSocketCloseCode(); };
        ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
        EXPECT_TRUE(client.WaitForEvent("disconnected"));
        EXPECT_TRUE(WaitFor([&] { return code_in_callback != 0; }));
        EXPECT_EQ(client.GetEvents(), (Events{"connected", "disconnected"}));
        EXPECT_EQ(client.GetErrors(), Events()); // this is not an error
        EXPECT_EQ(code_in_callback, item.code);
        EXPECT_EQ(client.GetWebSocketCloseReason(), item.reason);
    }
}

TEST_F(WebSocketClientTest, ClosedByServerClass) {
    EchoServer server;
    server.on_message = [&](Context* ctx_ptr, const std::string&) {
        EXPECT_TRUE(server.CloseWebSocketById(ctx_ptr->connection_id, 1001, "restart"));
    };
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    const Clock::time_point start = Clock::now();
    EXPECT_TRUE(client.SendText("x"));
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_LT(ElapsedMs(start), 1500); // the server closes the connection, no time limit is used
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1001);
    EXPECT_EQ(client.GetWebSocketCloseReason(), "restart");
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 1; }));
}

// The server must close the connection. If it does not, the client does it after 2 seconds.
TEST_F(WebSocketClientTest, ServerDoesNotCloseTheConnection) {
    FakeServer server({[](Connection& connection) {
        connection.Accept();
        connection.Send(MakeFrame(CLOSE, CodeBytes(1000)));
        connection.Expect(CLOSE, CodeBytes(1000));
        EXPECT_TRUE(connection.IsClosed());
    }});
    TestClient client;
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    const Clock::time_point start = Clock::now();
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_GE(ElapsedMs(start), 1500);
    EXPECT_LT(ElapsedMs(start), 4000);
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1000);
}

TEST_F(WebSocketClientTest, CloseWebSocket) {
    FakeServer server({[](Connection& connection) {
        connection.Accept();
        connection.Expect(TEXT, "last");
        connection.Expect(CLOSE, CodeBytes(4002) + "\xC3\xA4");
        connection.Send(MakeFrame(TEXT, "too late") + MakeFrame(PING, "too late") +
                        MakeFrame(CLOSE, CodeBytes(4002)));
        SleepMs(50);
    }, [](Connection& connection) {
        connection.Accept();
        connection.Expect(CLOSE, CodeBytes(1000)); // Disconnect()
    }});
    TestClient client;
    ASSERT_TRUE(client.SetAutoReconnect(1, 1));
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    EXPECT_TRUE(client.SendText("last"));
    EXPECT_TRUE(client.CloseWebSocket(4002, "\xC3\xA4"));
    EXPECT_FALSE(client.SendText("x"));
    EXPECT_EQ(client.GetLastErrMsg(), "not connected");
    EXPECT_FALSE(client.SendPingToServer());
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    SleepMs(50);
    EXPECT_FALSE(client.CloseWebSocket());
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "disconnected"})); // not connected again
    EXPECT_EQ(client.GetWebSocketCloseCode(), 4002);
    EXPECT_FALSE(client.IsConnected());
    // The object can be used again.
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    EXPECT_TRUE(client.IsConnected());
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1006);
}

TEST_F(WebSocketClientTest, CloseWebSocketInCallbacks) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    for (const bool is_connected_callback : {true, false}) {
        TestClient client;
        client.on_connected = [&] {
            EXPECT_TRUE(client.SendText("a"));
            EXPECT_TRUE(client.SendText("b"));
            if (is_connected_callback) {
                EXPECT_TRUE(client.CloseWebSocket());
            }
        };
        client.on_message = [&](const std::string&) { EXPECT_TRUE(client.CloseWebSocket()); };
        EXPECT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
        EXPECT_TRUE(client.WaitForEvent("disconnected"));
        EXPECT_EQ(client.GetEvents(),
                  is_connected_callback ? (Events{"connected", "disconnected"}) :
                                          (Events{"connected", "text:a", "disconnected"}));
        EXPECT_EQ(client.GetWebSocketCloseCode(), 1000);
    }
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 2; }));
    EXPECT_EQ(server.message_cnt, 4);
}

TEST_F(WebSocketClientTest, ServerDoesNotAnswerTheCloseFrame) {
    FakeServer server({[](Connection& connection) {
        connection.Accept();
        connection.Expect(CLOSE, CodeBytes(1000));
        EXPECT_TRUE(connection.IsClosed());
    }});
    TestClient client;
    client.SetCloseTimeout(1);
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    const Clock::time_point start = Clock::now();
    EXPECT_TRUE(client.CloseWebSocket());
    EXPECT_TRUE(client.IsConnected());
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_GE(ElapsedMs(start), 900);
    EXPECT_LT(ElapsedMs(start), 3000);
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1006);
}

// Everything that is waiting is sent before the close frame. The time limit begins after that.
TEST_F(WebSocketClientTest, CloseWebSocketAfterWaitingData) {
    const std::string message = MakePattern(1000000);
    const int cnt = 20;
    FakeServer server({[&](Connection& connection) {
        connection.Accept();
        SleepMs(1500);
        for (int i = 0; i < cnt; i++) {
            std::string payload;
            ASSERT_EQ(connection.ReadFrame(&payload), static_cast<int>(BINARY));
            ASSERT_TRUE(payload == message);
        }
        connection.Expect(CLOSE, CodeBytes(1000));
        connection.Send(MakeFrame(CLOSE, CodeBytes(1000)));
    }});
    TestClient client;
    client.SetMaxPendingSendSize(0);
    client.SetCloseTimeout(1);
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    for (int i = 0; i < cnt; i++) {
        ASSERT_TRUE(client.SendBinary(message)) << client.GetLastErrMsg();
    }
    EXPECT_GT(client.GetPendingSendSize(), 0u);
    EXPECT_TRUE(client.CloseWebSocket());
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1000);
}

// There is no room for the close frame, but the client does not wait forever.
TEST_F(WebSocketClientTest, CloseFrameIsRefused) {
    std::atomic<bool> is_reading {false};
    FakeServer server({[&](Connection& connection) {
        connection.Accept();
        EXPECT_TRUE(WaitFor([&] { return is_reading.load(); }));
        std::string payload;
        int opcode = 0;
        while ((opcode = connection.ReadFrame(&payload)) == BINARY) {
        }
        EXPECT_EQ(opcode, -1);
        EXPECT_TRUE(connection.IsClosed());
    }});
    TestClient client;
    client.SetMaxPendingSendSize(300000);
    client.SetCloseTimeout(100); // there is no answer that is worth waiting for
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    while (client.SendBinary(MakePattern(100000))) {
    }
    while (client.SendBinary("")) {
    }
    EXPECT_TRUE(client.CloseWebSocket());
    is_reading = true;
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1006);
}

// It does not wait, but the server is told.
TEST_F(WebSocketClientTest, Disconnect) {
    for (const bool is_in_callback : {false, true}) {
        FakeServer server({[](Connection& connection) {
            connection.Accept();
            connection.Send(MakeFrame(TEXT, "x"));
            connection.Expect(CLOSE, CodeBytes(1000));
            EXPECT_TRUE(connection.IsClosed());
        }});
        TestClient client;
        ASSERT_TRUE(client.SetAutoReconnect(1, 1));
        if (is_in_callback) {
            client.on_message = [&](const std::string&) { client.Disconnect(); };
        }
        ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
        EXPECT_TRUE(client.WaitForEvent("text:x"));
        const Clock::time_point start = Clock::now();
        client.Disconnect();
        EXPECT_LT(ElapsedMs(start), 1000);
        EXPECT_FALSE(client.IsConnected());
        EXPECT_EQ(client.GetEvents(), (Events{"connected", "text:x"}));
    }
}

// A frame that was sent only in part must not be followed by a close frame.
TEST_F(WebSocketClientTest, DisconnectWhileDataIsWaiting) {
    std::atomic<bool> is_reading {false};
    std::atomic<int> sent_cnt {0};
    FakeServer server({[&](Connection& connection) {
        connection.Accept();
        EXPECT_TRUE(WaitFor([&] { return is_reading.load(); }));
        std::string payload;
        int opcode = 0;
        int received_cnt = 0;
        while ((opcode = connection.ReadFrame(&payload)) == BINARY) {
            received_cnt++;
        }
        // The system may have taken all of it just before Disconnect().
        EXPECT_TRUE(opcode == -1 || (opcode == CLOSE && received_cnt == sent_cnt)) << opcode;
    }});
    TestClient client;
    client.SetMaxPendingSendSize(0);
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    while (client.GetPendingSendSize() == 0) {
        ASSERT_TRUE(client.SendBinary(MakePattern(1000000))) << client.GetLastErrMsg();
        sent_cnt++;
    }
    client.Disconnect();
    is_reading = true;
}

////////////////////////////////////////////////////////////////////////////////
// SetAutoPing()
////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketClientTest, AutoPing) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    ASSERT_TRUE(client.SetAutoPing(1));
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    const Clock::time_point start = Clock::now();
    EXPECT_TRUE(client.WaitForEvent("pong", 3));
    EXPECT_GE(ElapsedMs(start), 2500);
    EXPECT_LT(ElapsedMs(start), 5000);
    EXPECT_TRUE(client.IsConnected());
    EXPECT_EQ(client.GetErrors(), Events());
}

// The answer comes a little later than the next ping would be sent.
TEST_F(WebSocketClientTest, AutoPingWithSlowServer) {
    FakeServer server({[](Connection& connection) {
        connection.Accept();
        connection.Expect(PING, "");
        SleepMs(1500);
        connection.Send(MakeFrame(PONG, ""));
        connection.Expect(PING, "");
    }});
    TestClient client;
    ASSERT_TRUE(client.SetAutoPing(1));
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "pong", "disconnected"}));
    EXPECT_EQ(client.GetErrors(), Events());
}

TEST_F(WebSocketClientTest, AutoPingFindsDeadServer) {
    std::atomic<bool> is_finished {false};
    FakeServer server({[&](Connection& connection) {
        connection.Accept();
        connection.Expect(PING, "");
        EXPECT_TRUE(WaitFor([&] { return is_finished.load(); })); // no answer
    }, [](Connection& connection) {
        connection.Accept();
        connection.Expect(CLOSE, CodeBytes(1000));
    }});
    TestClient client;
    ASSERT_TRUE(client.SetAutoPing(1));
    ASSERT_TRUE(client.SetAutoReconnect(1, 1));
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    const Clock::time_point start = Clock::now();
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    is_finished = true;
    EXPECT_GE(ElapsedMs(start), 1900);
    EXPECT_LT(ElapsedMs(start), 5000);
    EXPECT_EQ(client.GetErrors(), Events{"websocket error [the server does not answer the ping]"});
    EXPECT_TRUE(client.WaitForEvent("connected", 2));
}

// The answer is waiting in the socket, but the callback takes longer than the interval.
TEST_F(WebSocketClientTest, AutoPingWithSlowCallback) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    ASSERT_TRUE(client.SetAutoPing(1));
    client.on_message = [](const std::string&) { SleepMs(2500); };
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    SleepMs(990); // the ping is sent at about the same time as the message
    EXPECT_TRUE(client.SendText("a"));
    EXPECT_TRUE(client.SendText("b"));
    EXPECT_TRUE(client.WaitForEvent("text:b"));
    EXPECT_TRUE(client.WaitForEvent("pong", 1));
    EXPECT_TRUE(client.IsConnected());
    EXPECT_EQ(client.GetErrors(), Events());
}

// The ping has to wait behind a lot of data.
TEST_F(WebSocketClientTest, AutoPingWhileSendingMuch) {
    const std::string message = MakePattern(1000000);
    const int cnt = 80;
    FakeServer server({[&](Connection& connection) {
        connection.Accept();
        int message_cnt = 0;
        std::string payload;
        while (message_cnt < cnt) {
            const int opcode = connection.ReadFrame(&payload);
            ASSERT_NE(opcode, -1) << "disconnected";
            message_cnt += opcode == BINARY ? 1 : 0;
            SleepMs(50);
        }
        connection.Send(MakeFrame(TEXT, "got it"));
        while (connection.ReadFrame(&payload) == PING) {
        }
    }});
    TestClient client;
    client.SetMaxPendingSendSize(0);
    ASSERT_TRUE(client.SetAutoPing(1));
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    for (int i = 0; i < cnt; i++) {
        ASSERT_TRUE(client.SendBinary(message));
    }
    // This takes a long time with a sanitizer.
    EXPECT_TRUE(WaitFor([&] { return client.Count("text:got it") == 1; }, 60000));
    EXPECT_EQ(client.Count("disconnected"), 0);
    EXPECT_EQ(client.GetErrors(), Events());
}

////////////////////////////////////////////////////////////////////////////////
// SetAutoReconnect()
////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketClientTest, ReconnectsWithNewHeader) {
    std::mutex lock;
    std::vector<std::string> tokens;
    const auto keep_token = [&](const std::string& request) {
        std::lock_guard<std::mutex> guard(lock);
        tokens.push_back(Connection::GetHeader(request, "Authorization"));
    };
    FakeServer server({[&](Connection& connection) {
        keep_token(connection.Accept());
        connection.Send(MakeFrame(CLOSE, CodeBytes(4001) + "token expired"));
        connection.Expect(CLOSE, CodeBytes(4001));
    }, [&](Connection& connection) { // is busy
        keep_token(connection.ReadRequest());
        connection.Send("HTTP/1.1 503 Service Unavailable\r\n\r\n");
    }, [&](Connection& connection) { // breaks down
        keep_token(connection.ReadRequest());
    }, [&](Connection& connection) {
        keep_token(connection.Accept());
        connection.Expect(TEXT, "login");
        connection.Expect(CLOSE, CodeBytes(1000));
    }});
    TestClient client;
    ASSERT_TRUE(client.SetWebSocketHeader("Authorization", "old"));
    ASSERT_TRUE(client.SetAutoReconnect(1, 1));
    client.on_connected = [&] {
        if (client.Count("connected") == 2) {
            EXPECT_TRUE(client.SendText("login"));
        }
    };
    client.on_disconnected = [&] {
        EXPECT_EQ(client.GetWebSocketCloseCode(), 4001);
        EXPECT_TRUE(client.SetWebSocketHeader("Authorization", "new"));
    };
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    EXPECT_TRUE(client.WaitForEvent("connected", 2));
    EXPECT_TRUE(WaitFor([&] { return client.IsConnected(); }));
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "disconnected", "connected"}));
    EXPECT_EQ(client.GetErrors(), (Events{
        "connecting again failed : websocket handshake error [HTTP/1.1 503 Service Unavailable]",
        "connecting again failed : websocket handshake error [disconnected by the server]"}));
    client.Disconnect();
    EXPECT_TRUE(WaitFor([&] {
        std::lock_guard<std::mutex> guard(lock);
        return tokens.size() == 4;
    }));
    std::lock_guard<std::mutex> guard(lock);
    EXPECT_EQ(tokens, (Events{"old", "new", "new", "new"}));
}

TEST_F(WebSocketClientTest, ReconnectsToServerClass) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    TestClient client;
    ASSERT_TRUE(client.SetAutoReconnect(1, 20));
    ASSERT_TRUE(client.InitWebSocketClient(server.url)) << client.GetLastErrMsg();
    for (int i = 1; i <= 20; i++) {
        const std::string text = "message " + std::to_string(i);
        ASSERT_TRUE(client.SendText(text)) << client.GetLastErrMsg();
        ASSERT_TRUE(client.WaitForEvent("text:" + text));
        ASSERT_TRUE(i % 2 == 0 ? server.DisconnectById(server.last_id) :
                                 server.CloseWebSocketById(server.last_id));
        ASSERT_TRUE(client.WaitForEvent("connected", i + 1));
        ASSERT_TRUE(WaitFor([&] { return client.IsConnected(); }));
        EXPECT_EQ(client.Count("disconnected"), i);
    }
}

TEST_F(WebSocketClientTest, DisconnectStopsReconnecting) {
    FakeServer server({[](Connection& connection) {
        connection.Accept();
        connection.Send(MakeFrame(CLOSE, CodeBytes(4003)));
        connection.Expect(CLOSE, CodeBytes(4003));
    }});
    TestClient client;
    ASSERT_TRUE(client.SetAutoReconnect(1, 1));
    client.on_disconnected = [&] {
        if (client.GetWebSocketCloseCode() == 4003) {
            client.Disconnect(); // connecting again would be useless
        }
    };
    ASSERT_TRUE(client.InitWebSocketClient(server.GetUrl())) << client.GetLastErrMsg();
    EXPECT_TRUE(client.WaitForEvent("disconnected"));
    SleepMs(100);
    EXPECT_EQ(client.GetEvents(), (Events{"connected", "disconnected"}));
    EXPECT_EQ(client.GetErrors(), Events()); // it did not try
}

} // namespace
