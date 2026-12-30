// Tests of the WebSocket server. WebSocketFormatTest : without sockets.
// WebSocketTest : ASockWebSocketServer and plain sockets that send every byte themselves, so they
// can violate the protocol too. The TLS version is tested in tls_test.cpp.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#define ASOCK_CHECK_SENDDATA 1 // check it in release builds too
#include "asock/asock_websocket_server.hpp"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <arpa/inet.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace {

using asock::ASockWebSocketServer;
using asock::Context;
using asock::WebSocketRequest;

const char* const LOCAL_IP = "127.0.0.1";
// The example of RFC 6455 1.3
const char* const KEY = "dGhlIHNhbXBsZSBub25jZQ==";
const char* const ACCEPT_KEY = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

enum Opcode { CONTINUATION = 0, TEXT = 1, BINARY = 2, CLOSE = 8, PING = 9, PONG = 10 };

////////////////////////////////////////////////////////////////////////////////
void SleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool WaitFor(const std::function<bool()>& condition, int timeout_ms = 5000) {
    for (int waited = 0; waited < timeout_ms; waited += 5) {
        if (condition()) {
            return true;
        }
        SleepMs(5);
    }
    return condition();
}

// A port below the range that the system uses for outgoing connections
int NextPort() {
    static int offset = (static_cast<int>(getpid()) % 9000 * 131) % 9000;
    offset = (offset + 1) % 9000;
    return 11000 + offset;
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

////////////////////////////////////////////////////////////////////////////////
// A frame of a client
struct Frame {
    int         opcode {TEXT};
    std::string payload;
    bool        is_last {true};
    bool        is_masked {true};
    int         reserved_bits {0}; // 0x40, 0x20, 0x10
    int         len_field_size {-1}; // -1 : the shortest one. 0, 2 or 8

    Frame(int opcode_value, const std::string& payload_value, bool is_last_value = true)
        : opcode(opcode_value), payload(payload_value), is_last(is_last_value) {}

    std::string Build() const {
        const size_t len = payload.length();
        const int field_size = len_field_size >= 0 ? len_field_size :
                               (len < 126 ? 0 : (len <= 0xFFFF ? 2 : 8));
        const int short_len = field_size == 0 ? static_cast<int>(len) :
                              (field_size == 2 ? 126 : 127);
        std::string frame = Bytes({(is_last ? 0x80 : 0) | reserved_bits | opcode,
                                   (is_masked ? 0x80 : 0) | short_len});
        for (int i = field_size - 1; i >= 0; i--) {
            frame += static_cast<char>((static_cast<uint64_t>(len) >> (i * 8)) & 0xFF);
        }
        if (!is_masked) {
            return frame + payload;
        }
        const std::string mask = Bytes({0x37, 0xFA, 0x21, 0x3D});
        frame += mask;
        for (size_t i = 0; i < len; i++) {
            frame += static_cast<char>(payload[i] ^ mask[i % 4]);
        }
        return frame;
    }
};
std::string MakeFrame(int opcode, const std::string& payload, bool is_last = true) {
    return Frame(opcode, payload, is_last).Build();
}
std::string MakeCloseFrame(int code, const std::string& reason = "") {
    return MakeFrame(CLOSE, Bytes({code >> 8, code & 0xFF}) + reason);
}

std::string MakeRequest(const std::string& path = "/", const std::string& more_headers = "") {
    return "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
           "Connection: keep-alive, Upgrade\r\nSec-WebSocket-Key: " + KEY + "\r\n"
           "Sec-WebSocket-Version: 13\r\n" + more_headers + "\r\n";
}

////////////////////////////////////////////////////////////////////////////////
class Peer {
  public:
    ~Peer() { Close(); }

    bool Connect(int port) {
        Close();
        sock_ = socket(AF_INET, SOCK_STREAM, 0);
        is_open_ = true;
        sockaddr_in addr;
        memset(&addr, 0x00, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<unsigned short>(port));
        inet_pton(AF_INET, LOCAL_IP, &addr.sin_addr);
#ifdef _WIN32
        const DWORD timeout = 5000;
#else
        struct timeval timeout;
        timeout.tv_sec = 5;
        timeout.tv_usec = 0;
#endif
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
        return connect(sock_, (const sockaddr*)&addr, sizeof(addr)) == 0;
    }
    // Connects, and completes the handshake.
    bool Open(int port, const std::string& path = "/") {
        if (!Connect(port)) {
            return false;
        }
        Send(MakeRequest(path));
        return ReadHead().compare(0, 13, "HTTP/1.1 101 ") == 0;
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
                return; // the server has closed the connection
            }
            pos += static_cast<size_t>(sent_len);
        }
    }
    // The answer of the server without its body. Empty : it did not come
    std::string ReadHead() {
        while (true) {
            const size_t end = received_.find("\r\n\r\n");
            if (end != std::string::npos) {
                const std::string head = received_.substr(0, end + 4);
                received_.erase(0, end + 4);
                return head;
            }
            if (!Recv()) {
                return "";
            }
        }
    }
    // Reads one frame. returns -1 if it does not come. The server must not use a mask.
    int ReadFrame(std::string* payload) {
        payload->clear();
        if (!Fill(2)) {
            return -1;
        }
        const int first = static_cast<unsigned char>(received_[0]);
        size_t len = static_cast<unsigned char>(received_[1]);
        EXPECT_EQ(first & 0xF0, 0x80);
        EXPECT_LT(len, 128u);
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
        if (!Fill(2 + field_size + len)) {
            return -1;
        }
        *payload = received_.substr(2 + field_size, len);
        received_.erase(0, 2 + field_size + len);
        return first & 0x0F;
    }
    // Is this the next frame?
    void Expect(int opcode, const std::string& payload) {
        std::string received;
        ASSERT_EQ(ReadFrame(&received), opcode);
        ASSERT_EQ(received.length(), payload.length());
        ASSERT_TRUE(received == payload);
    }
    // Does the server close the connection with this code? 0 : without a code
    void ExpectClose(int code, const std::string& reason = "") {
        std::string payload;
        ASSERT_EQ(ReadFrame(&payload), static_cast<int>(CLOSE));
        EXPECT_EQ(payload, code == 0 ? "" : Bytes({code >> 8, code & 0xFF}) + reason);
        EXPECT_TRUE(IsClosed());
    }
    // The server sends nothing more.
    bool IsClosed() {
        return received_.empty() && !Recv() && is_end_;
    }
    void Close() {
        if (is_open_) {
#ifdef _WIN32
            closesocket(sock_);
#else
            close(sock_);
#endif
        }
        is_open_ = false;
        is_end_ = false;
        received_.clear();
    }

  private:
    bool Recv() {
        char buffer[16 * 1024];
        const auto len = recv(sock_, buffer, sizeof(buffer), 0);
        is_end_ = len == 0;
        if (len <= 0) {
            return false;
        }
        received_.append(buffer, static_cast<size_t>(len));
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
    bool            is_open_ {false};
    bool            is_end_ {false};
    std::string     received_;
};

////////////////////////////////////////////////////////////////////////////////
// Sends every message back. Counts the callbacks.
class EchoServer : public ASockWebSocketServer {
  public:
    ~EchoServer() override { StopServer(); }

    bool Run(size_t max_data_len = asock::DEFAULT_BUFFER_SIZE) {
        port = NextPort();
        return RunWebSocketServer(LOCAL_IP, port, max_data_len);
    }
    void SetHandshakeTimeout(int secs) { tls_handshake_timeout_secs_ = secs; }
    uint64_t LastId() const { return last_id; }

    int                   port {0};
    std::atomic<int>      request_cnt {0};
    std::atomic<int>      connected_cnt {0};
    std::atomic<int>      disconnected_cnt {0};
    std::atomic<int>      message_cnt {0};
    std::atomic<int>      pong_cnt {0};
    std::atomic<uint64_t> last_id {0};
    std::function<bool(Context*, const WebSocketRequest&)> on_request;
    std::function<void(Context*)> on_connected;
    std::function<void(Context*, const std::string&)> on_message; // instead of the echo

  private:
    bool OnWebSocketRequest(Context* ctx_ptr, const WebSocketRequest& request) override {
        request_cnt++;
        return on_request == nullptr || on_request(ctx_ptr, request);
    }
    void OnClientConnected(Context* ctx_ptr) override {
        last_id = ctx_ptr->connection_id;
        if (on_connected != nullptr) {
            on_connected(ctx_ptr);
        }
        connected_cnt++;
    }
    void OnClientDisconnected(Context*) override { disconnected_cnt++; }
    void OnRecvedPong(Context*) override { pong_cnt++; }
    bool OnRecvedCompleteData(Context* ctx_ptr, const char* const data, size_t len) override {
        message_cnt++;
        if (on_message != nullptr) {
            on_message(ctx_ptr, std::string(data, len));
            return true;
        }
        const bool is_ok = IsTextMessage(ctx_ptr) ? SendText(ctx_ptr, data, len) :
                                                    SendBinary(ctx_ptr, data, len);
        EXPECT_TRUE(is_ok) << GetLastErrMsg();
        return is_ok;
    }
};

class WebSocketTest : public ::testing::Test {
  protected:
#ifdef _WIN32
    void SetUp() override {
        WSADATA wsa_data;
        ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa_data), 0);
    }
    void TearDown() override { WSACleanup(); }
#endif
    // Is the server still able to serve a new client?
    static void CheckServing(EchoServer& server) {
        Peer peer;
        ASSERT_TRUE(peer.Open(server.port));
        peer.Send(MakeFrame(TEXT, "still here"));
        peer.Expect(TEXT, "still here");
    }
    // The server must answer this with a close frame.
    static void CheckViolation(const std::string& data, int code) {
        EchoServer server;
        ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
        Peer peer;
        ASSERT_TRUE(peer.Open(server.port));
        peer.Send(data);
        peer.ExpectClose(code);
        peer.Close();
        EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 1; }));
        EXPECT_EQ(server.message_cnt, 0);
        CheckServing(server);
    }
};

////////////////////////////////////////////////////////////////////////////////
// without sockets
////////////////////////////////////////////////////////////////////////////////
std::string ToHex(const std::string& data) {
    std::string hex;
    for (const char ch : data) {
        const int byte = static_cast<unsigned char>(ch);
        hex += "0123456789abcdef"[byte >> 4];
        hex += "0123456789abcdef"[byte & 0xF];
    }
    return hex;
}

TEST(WebSocketFormatTest, Sha1) {
    // the examples of FIPS 180
    EXPECT_EQ(ToHex(asock::Sha1("abc")), "a9993e364706816aba3e25717850c26c9cd0d89d");
    EXPECT_EQ(ToHex(asock::Sha1("")), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    EXPECT_EQ(ToHex(asock::Sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
              "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    EXPECT_EQ(ToHex(asock::Sha1(std::string(1000000, 'a'))),
              "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
}

TEST(WebSocketFormatTest, AcceptKey) {
    // the examples of RFC 4648
    EXPECT_EQ(asock::EncodeBase64(""), "");
    EXPECT_EQ(asock::EncodeBase64("f"), "Zg==");
    EXPECT_EQ(asock::EncodeBase64("fo"), "Zm8=");
    EXPECT_EQ(asock::EncodeBase64("foo"), "Zm9v");
    EXPECT_EQ(asock::EncodeBase64("foobar"), "Zm9vYmFy");
    EXPECT_EQ(asock::GetWebSocketAcceptKey(KEY), ACCEPT_KEY);
    EXPECT_TRUE(asock::IsValidWebSocketKey(KEY));
    for (const char* key : {"", "dGhlIHNhbXBsZSBub25jZQ=", "dGhlIHNhbXBsZSBub25jZQAA",
                            "dGhlIHNhbXBsZSBub25j*Q==", "dGhlIHNhbXBsZSBub25jZQ==, a"}) {
        EXPECT_FALSE(asock::IsValidWebSocketKey(key)) << key;
    }
}

TEST(WebSocketFormatTest, Utf8) {
    const std::vector<std::string> valid = {
        "", "a", "plain ascii text that is longer than 8 bytes",
        "\xEC\x95\x88\xEB\x85\x95 hello \xEC\x95\x88\xEB\x85\x95",
        "\xC2\x80", "\xDF\xBF", "\xE0\xA0\x80", "\xED\x9F\xBF", "\xEE\x80\x80", "\xEF\xBF\xBF",
        "\xF0\x90\x80\x80", "\xF4\x8F\xBF\xBF", std::string(3, '\0')};
    const std::vector<std::string> invalid = {
        "\x80", "\xBF", "\xC0\x80", "\xC1\xBF",      // no first byte, longer than necessary
        "\xE0\x9F\xBF", "\xF0\x8F\xBF\xBF",
        "\xED\xA0\x80", "\xED\xBF\xBF",              // surrogates
        "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xFF", // above U+10FFFF
        "\xC2" "a", "\xE1\x80" "a", "\xF1\x80\x80" "a",
        "12345678\xFF", "1234567\xC2",
        "\xBE\xC8\xB3\xE7"};                         // korean text in CP949
    for (const std::string& text : valid) {
        EXPECT_TRUE(asock::IsValidUtf8(text.data(), text.length())) << ToHex(text);
        // the same byte by byte
        asock::Utf8Checker checker;
        for (const char ch : text) {
            EXPECT_TRUE(checker.Check(&ch, 1)) << ToHex(text);
        }
        EXPECT_TRUE(checker.IsComplete()) << ToHex(text);
    }
    for (const std::string& text : invalid) {
        EXPECT_FALSE(asock::IsValidUtf8(text.data(), text.length())) << ToHex(text);
        asock::Utf8Checker checker;
        bool is_ok = true;
        for (const char ch : text) {
            is_ok = is_ok && checker.Check(&ch, 1);
        }
        EXPECT_FALSE(is_ok && checker.IsComplete()) << ToHex(text);
    }
    EXPECT_FALSE(asock::IsValidUtf8("\xE1\x80", 2)); // not complete
}

TEST(WebSocketFormatTest, Request) {
    const auto parse = [](const std::string& request, WebSocketRequest* result = nullptr) {
        WebSocketRequest local;
        return (result != nullptr ? result : &local)->Parse(
            request.substr(0, request.length() - 2)); // without the empty line
    };
    WebSocketRequest request;
    EXPECT_EQ(parse(MakeRequest("/chat?room=%201", "Origin:https://a.example \r\nX-A: 1\r\n"
                                "cookie: a=b; c=d\r\nx-a:2\r\nX-Empty:\r\n"), &request), "");
    EXPECT_EQ(request.path, "/chat?room=%201");
    EXPECT_EQ(request.GetHeader("ORIGIN"), "https://a.example");
    EXPECT_EQ(request.GetHeader("Cookie"), "a=b; c=d");
    EXPECT_EQ(request.GetHeader("x-A"), "1, 2");
    EXPECT_EQ(request.GetHeader("X-Empty"), "");
    EXPECT_EQ(request.GetHeader("X-None"), "");

    const auto replace = [](const std::string& from, const std::string& to) {
        std::string text = MakeRequest();
        text.replace(text.find(from), from.length(), to);
        return text;
    };
    EXPECT_EQ(parse(replace("websocket", "WebSocket")), "");
    EXPECT_EQ(parse(replace("keep-alive, Upgrade", "upgrade")), "");
    EXPECT_EQ(parse(replace("GET", "POST")), "405 Method Not Allowed");
    EXPECT_EQ(parse(replace("HTTP/1.1", "HTTP/1.0")), "505 HTTP Version Not Supported");
    EXPECT_EQ(parse(replace("Upgrade: websocket\r\n", "")), "426 Upgrade Required");
    EXPECT_EQ(parse(replace("Upgrade: websocket", "Upgrade: websocket2")), "426 Upgrade Required");
    EXPECT_EQ(parse(replace("keep-alive, Upgrade", "keep-alive")), "426 Upgrade Required");
    EXPECT_EQ(parse(replace("Version: 13", "Version: 8")), "426 Upgrade Required");
    EXPECT_EQ(parse(replace("Host: 127.0.0.1\r\n", "")), "400 Bad Request");
    EXPECT_EQ(parse(replace(KEY, "short")), "400 Bad Request");
    EXPECT_EQ(parse(replace("Host: ", "Host : ")), "400 Bad Request");
    EXPECT_EQ(parse(replace("Host: ", " Host: ")), "400 Bad Request");
    EXPECT_EQ(parse(replace("Host: ", ": ")), "400 Bad Request");
    EXPECT_EQ(parse(replace("Host: 127.0.0.1", "Host")), "400 Bad Request");
    EXPECT_EQ(parse(replace("127.0.0.1", "127.0\n0.1")), "400 Bad Request");
    EXPECT_EQ(parse(replace("127.0.0.1", "127.0\r0.1")), "400 Bad Request");
    EXPECT_EQ(parse(replace("127.0.0.1", std::string("127\0", 4))), "400 Bad Request");
    EXPECT_EQ(parse(replace("GET / ", "GET /a b ")), "400 Bad Request");
    EXPECT_EQ(parse(replace("GET / HTTP/1.1", "GET /")), "400 Bad Request");
    EXPECT_EQ(parse(replace("GET / HTTP/1.1", "")), "400 Bad Request");
    EXPECT_EQ(parse(MakeRequest("/", "Content-Length: 5\r\n")), "400 Bad Request");
    EXPECT_EQ(parse(MakeRequest("/", "Transfer-Encoding: chunked\r\n")), "400 Bad Request");
}

// Something was used even if the rest of a frame, without its header, is invalid.
TEST(WebSocketFormatTest, ReaderFailsInSecondPiece) {
    const std::string data = MakeFrame(TEXT, "ab\xFF" "cd");
    asock::WebSocketReader reader;
    size_t used_len = 0;
    EXPECT_EQ(reader.Read(data.data(), 7, 100, &used_len), asock::WEBSOCKET_EVENT_NEED_MORE);
    EXPECT_EQ(used_len, 7u);
    EXPECT_EQ(reader.Read(data.data() + 7, 4, 100, &used_len), asock::WEBSOCKET_EVENT_FAILED);
    EXPECT_EQ(used_len, 4u);
    EXPECT_EQ(reader.GetCloseCode(), 1007);
}

// The result must not depend on how the data is divided.
TEST(WebSocketFormatTest, ReaderAnyPieces) {
    std::string data;
    std::vector<std::string> expected;
    for (const size_t len : {0u, 1u, 7u, 8u, 9u, 125u, 126u, 127u, 300u, 65535u, 65536u, 70000u}) {
        const std::string payload = MakePattern(len);
        data += MakeFrame(BINARY, payload);
        expected.push_back("message " + payload);
        // in 3 frames, with a ping between them
        data += MakeFrame(TEXT, payload.substr(0, len / 3), false);
        data += MakeFrame(PING, "ping");
        data += MakeFrame(CONTINUATION, payload.substr(len / 3, len / 3), false);
        data += MakeFrame(CONTINUATION, payload.substr(len / 3 * 2));
        expected.push_back("ping ping");
        expected.push_back("message " + payload);
    }
    data += MakeCloseFrame(1000, "bye");
    expected.push_back("close 1000");

    for (const size_t piece_len : {1u, 2u, 3u, 5u, 13u, 14u, 15u, 1000u, 10000000u}) {
        asock::WebSocketReader reader;
        std::vector<std::string> events;
        for (size_t begin = 0; begin < data.length(); begin += piece_len) {
            const std::string piece = data.substr(begin, piece_len);
            size_t pos = 0;
            while (pos < piece.length()) {
                size_t used_len = 0;
                const auto event = reader.Read(piece.data() + pos, piece.length() - pos,
                                               1000000, &used_len);
                ASSERT_GT(used_len, 0u);
                pos += used_len;
                ASSERT_LE(pos, piece.length());
                if (event == asock::WEBSOCKET_EVENT_MESSAGE) {
                    events.push_back("message " + reader.GetMessageData());
                    reader.ReleaseMessage(100);
                } else if (event == asock::WEBSOCKET_EVENT_PING) {
                    events.push_back("ping " + reader.GetControlData());
                } else if (event == asock::WEBSOCKET_EVENT_CLOSE) {
                    events.push_back("close " + std::to_string(reader.GetCloseCode()));
                } else {
                    ASSERT_EQ(event, asock::WEBSOCKET_EVENT_NEED_MORE);
                }
            }
        }
        EXPECT_TRUE(events == expected) << piece_len;
    }
}

////////////////////////////////////////////////////////////////////////////////
// handshake
////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketTest, Handshake) {
    EchoServer server;
    std::string path;
    std::string origin;
    server.on_request = [&](Context* ctx_ptr, const WebSocketRequest& request) {
        path = request.path;
        origin = request.GetHeader("Origin");
        EXPECT_EQ(ctx_ptr->connection_id, 0u);
        EXPECT_FALSE(server.SendText(ctx_ptr, "too early", 9));
        ctx_ptr->user_data = std::make_shared<std::string>("name");
        return true;
    };
    server.on_connected = [&](Context* ctx_ptr) {
        EXPECT_NE(ctx_ptr->connection_id, 0u);
        ASSERT_NE(ctx_ptr->user_data, nullptr);
        const std::string name = *static_cast<std::string*>(ctx_ptr->user_data.get());
        EXPECT_TRUE(server.SendText(ctx_ptr, name.data(), name.length()));
    };
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer peer;
    ASSERT_TRUE(peer.Connect(server.port));
    EXPECT_EQ(server.GetCountOfClients(), 0);
    peer.Send(MakeRequest("/chat?a=1", "Origin: https://a.example\r\n"));
    EXPECT_EQ(peer.ReadHead(), std::string("HTTP/1.1 101 Switching Protocols\r\n"
              "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ") +
              ACCEPT_KEY + "\r\n\r\n");
    peer.Expect(TEXT, "name");
    EXPECT_EQ(path, "/chat?a=1");
    EXPECT_EQ(origin, "https://a.example");
    EXPECT_EQ(server.GetCountOfClients(), 1);
    peer.Close();
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 1; }));
    EXPECT_EQ(server.GetCountOfClients(), 0);
}

// The request arrives byte by byte, or together with the first frames.
TEST_F(WebSocketTest, HandshakeAnyPieces) {
    EchoServer server;
    ASSERT_TRUE(server.Run(1)) << server.GetLastErrMsg(); // the smallest buffer
    const std::string data = MakeRequest("/", "Cookie: " + MakePattern(3000) + "\r\n") +
                             MakeFrame(TEXT, "first") + MakeFrame(BINARY, MakePattern(5000));
    for (const size_t piece_len : {data.length(), size_t(1000), size_t(1)}) {
        Peer peer;
        ASSERT_TRUE(peer.Connect(server.port));
        for (size_t pos = 0; pos < data.length(); pos += piece_len) {
            peer.Send(data.substr(pos, piece_len));
        }
        ASSERT_NE(peer.ReadHead(), "");
        peer.Expect(TEXT, "first");
        peer.Expect(BINARY, MakePattern(5000));
    }
}

TEST_F(WebSocketTest, RequestRefused) {
    EchoServer server;
    server.on_request = [](Context* ctx_ptr, const WebSocketRequest& request) {
        EXPECT_EQ(ctx_ptr->user_data, nullptr); // not the one of a former client
        ctx_ptr->user_data = std::make_shared<int>(1);
        return request.path != "/secret";
    };
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    const auto check = [&](const std::string& request, const std::string& status) {
        Peer peer;
        ASSERT_TRUE(peer.Connect(server.port));
        // These frames must not reach the user.
        peer.Send(request + MakeFrame(TEXT, "hi"));
        const std::string head = peer.ReadHead();
        EXPECT_EQ(head.substr(0, head.find("\r\n")), "HTTP/1.1 " + status);
        peer.Send(MakeFrame(TEXT, "hi"));
    };
    for (int i = 0; i < 20; i++) {
        check(MakeRequest("/secret"), "403 Forbidden");
    }
    check("GET / HTTP/1.1\r\nHost: a\r\n\r\n", "426 Upgrade Required"); // a browser
    check("POST / HTTP/1.1\r\nHost: a\r\n\r\n", "405 Method Not Allowed");
    check("\r\n\r\n", "400 Bad Request");
    check(MakeRequest("/", "Cookie: " + MakePattern(20000) + "\r\n"),
          "431 Request Header Fields Too Large");
    EXPECT_EQ(server.request_cnt, 20);
    EXPECT_EQ(server.connected_cnt, 0);
    EXPECT_EQ(server.message_cnt, 0);
    EXPECT_EQ(server.GetCountOfClients(), 0);
    CheckServing(server);
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 1; }));
    EXPECT_EQ(server.connected_cnt, 1);
}

TEST_F(WebSocketTest, HandshakeTimeout) {
    EchoServer server;
    server.SetHandshakeTimeout(1);
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer silent;
    ASSERT_TRUE(silent.Connect(server.port));
    Peer slow;
    ASSERT_TRUE(slow.Connect(server.port));
    slow.Send("GET / HTTP/1.1\r\n");
    Peer normal;
    ASSERT_TRUE(normal.Open(server.port));
    EXPECT_TRUE(silent.IsClosed());
    EXPECT_TRUE(slow.IsClosed());
    SleepMs(300);
    normal.Send(MakeFrame(TEXT, "hi")); // the time limit is only for the handshake
    normal.Expect(TEXT, "hi");
    EXPECT_EQ(server.connected_cnt, 1);
    EXPECT_EQ(server.disconnected_cnt, 0);
}

TEST_F(WebSocketTest, StopDuringHandshake) {
    EchoServer server;
    for (int i = 0; i < 3; i++) {
        ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
        Peer peers[5];
        for (Peer& peer : peers) {
            ASSERT_TRUE(peer.Connect(server.port));
            peer.Send("GET / HTTP/1.1\r\n");
        }
        CheckServing(server);
        server.StopServer();
    }
    EXPECT_EQ(server.connected_cnt, 3);
}

TEST_F(WebSocketTest, Subprotocol) {
    EchoServer server;
    EXPECT_FALSE(server.SetWebSocketProtocols({"mqtt", "a b"}));
    EXPECT_FALSE(server.SetWebSocketProtocols({""}));
    ASSERT_TRUE(server.SetWebSocketProtocols({"mqtt", "chat.v2"}));
    std::string protocol;
    server.on_request = [&](Context*, const WebSocketRequest& request) {
        protocol = request.protocol;
        return true;
    };
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    const auto check = [&](const std::string& headers, const std::string& expected) {
        Peer peer;
        ASSERT_TRUE(peer.Connect(server.port));
        peer.Send(MakeRequest("/", headers));
        const std::string head = peer.ReadHead();
        EXPECT_EQ(head.compare(0, 13, "HTTP/1.1 101 "), 0);
        EXPECT_EQ(protocol, expected);
        const std::string name = "Sec-WebSocket-Protocol: ";
        EXPECT_EQ(head.find(name) != std::string::npos, !expected.empty());
        EXPECT_EQ(head.find(name + expected + "\r\n") != std::string::npos, !expected.empty());
    };
    check("", "");
    check("Sec-WebSocket-Protocol: mqtt\r\n", "mqtt");
    check("Sec-WebSocket-Protocol: other , chat.v2,mqtt\r\n", "chat.v2");
    check("Sec-WebSocket-Protocol: other\r\nSec-WebSocket-Protocol: mqtt\r\n", "mqtt");
    check("Sec-WebSocket-Protocol: MQTT, other\r\n", ""); // upper and lower case are different
}

TEST_F(WebSocketTest, SocketOptions) {
    EchoServer server;
    EXPECT_TRUE(server.SetTcpNoDelay(true));
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer peer;
    ASSERT_TRUE(peer.Open(server.port));
    EXPECT_TRUE(WaitFor([&] { return server.connected_cnt == 1; }));
    bool is_on = false;
    EXPECT_TRUE(server.GetSocketOptionById(server.LastId(), IPPROTO_TCP, TCP_NODELAY, &is_on))
        << server.GetLastErrMsg();
    EXPECT_TRUE(is_on);
}

////////////////////////////////////////////////////////////////////////////////
// messages
////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketTest, EchoManySizes) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer peer;
    ASSERT_TRUE(peer.Open(server.port));
    std::string all;
    const std::vector<size_t> sizes = {0, 1, 7, 8, 125, 126, 127, 1400, 65535, 65536, 300000};
    for (const size_t size : sizes) {
        const std::string payload = MakePattern(size);
        peer.Send(MakeFrame(TEXT, payload));
        peer.Expect(TEXT, payload);
        all += MakeFrame(BINARY, payload);
    }
    std::thread sender([&] { peer.Send(all); });
    for (const size_t size : sizes) {
        peer.Expect(BINARY, MakePattern(size));
    }
    sender.join();
}

TEST_F(WebSocketTest, FragmentsAndPings) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer peer;
    ASSERT_TRUE(peer.Open(server.port));
    // A character is divided between two frames.
    peer.Send(MakeFrame(TEXT, "\xEC\x95", false) + MakeFrame(PING, "1") +
              MakeFrame(CONTINUATION, "", false) + MakeFrame(PONG, "not asked for") +
              MakeFrame(CONTINUATION, "\x88") + MakeFrame(PING, std::string(125, 'p')) +
              MakeFrame(BINARY, "", false) + MakeFrame(CONTINUATION, "\xFF"));
    peer.Expect(PONG, "1");
    peer.Expect(TEXT, "\xEC\x95\x88");
    peer.Expect(PONG, std::string(125, 'p'));
    peer.Expect(BINARY, "\xFF");
    EXPECT_EQ(server.pong_cnt, 1);

    ASSERT_TRUE(server.SendPingById(server.LastId()));
    peer.Expect(PING, "");
    peer.Send(MakeFrame(PONG, ""));
    EXPECT_TRUE(WaitFor([&] { return server.pong_cnt == 2; }));
}

TEST_F(WebSocketTest, ProtocolViolations) {
    Frame unmasked(TEXT, "hi");
    unmasked.is_masked = false;
    CheckViolation(unmasked.Build(), 1002);
    for (const int bits : {0x40, 0x20, 0x10}) {
        Frame reserved(TEXT, "hi");
        reserved.reserved_bits = bits;
        CheckViolation(reserved.Build(), 1002);
    }
    for (const int opcode : {3, 7, 11, 15}) {
        CheckViolation(MakeFrame(opcode, "hi"), 1002);
    }
    CheckViolation(MakeFrame(CONTINUATION, "hi"), 1002); // of nothing
    CheckViolation(MakeFrame(TEXT, "hi", false) + MakeFrame(TEXT, "hi"), 1002);
    CheckViolation(MakeFrame(PING, "hi", false), 1002);
    CheckViolation(MakeFrame(PING, std::string(126, 'p')), 1002);
    Frame longer(TEXT, "hi"); // the length is not in the shortest form
    longer.len_field_size = 2;
    CheckViolation(longer.Build(), 1002);
    longer.len_field_size = 8;
    CheckViolation(longer.Build(), 1002);
    CheckViolation(Bytes({0x82, 0xFF, 0x80, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4}), 1002);
    // the largest length : nothing must be allocated for it
    CheckViolation(Bytes({0x82, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 1, 2, 3, 4}),
                   1009);
}

TEST_F(WebSocketTest, InvalidText) {
    CheckViolation(MakeFrame(TEXT, "\xC0\x80"), 1007);
    CheckViolation(MakeFrame(TEXT, "\xEC\x95"), 1007); // not complete
    CheckViolation(MakeFrame(TEXT, "\xEC\x95", false) + MakeFrame(CONTINUATION, "a"), 1007);
    // reported before the message is complete
    CheckViolation(MakeFrame(TEXT, std::string(100, '\xFF')).substr(0, 50), 1007);

    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer peer;
    ASSERT_TRUE(peer.Open(server.port));
    ASSERT_TRUE(WaitFor([&] { return server.connected_cnt == 1; }));
    EXPECT_FALSE(server.SendTextById(server.LastId(), "\xBE\xC8", 2));
    EXPECT_NE(server.GetLastErrMsg().find("UTF-8"), std::string::npos);
    EXPECT_EQ(server.SendTextToAll("\xBE\xC8", 2), 0u);
    EXPECT_TRUE(server.SendBinaryById(server.LastId(), "\xBE\xC8", 2));
    peer.Expect(BINARY, "\xBE\xC8");
}

TEST_F(WebSocketTest, MaxPacketLen) {
    EchoServer server;
    EXPECT_FALSE(server.SetMaxPacketLen(0));
    EXPECT_FALSE(server.SetMaxPacketLen(asock::MAX_PROTOCOL_DATA_LEN));
    ASSERT_TRUE(server.SetMaxPacketLen(5)); // the handshake is larger
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer peer;
    ASSERT_TRUE(peer.Open(server.port));
    peer.Send(MakeFrame(TEXT, "12345"));
    peer.Expect(TEXT, "12345");
    peer.Send(MakeFrame(TEXT, "123", false) + MakeFrame(CONTINUATION, "45"));
    peer.Expect(TEXT, "12345");
    EXPECT_FALSE(server.SendTextById(server.LastId(), "123456", 6));
    EXPECT_EQ(server.SendBinaryToAll("123456", 6), 0u);
    EXPECT_FALSE(server.SendTextById(server.LastId(), nullptr, 1));
    peer.Send(MakeFrame(TEXT, "123", false) + MakeFrame(CONTINUATION, "456"));
    peer.ExpectClose(1009);
    ASSERT_TRUE(peer.Open(server.port));
    peer.Send(MakeFrame(TEXT, "123456").substr(0, 6)); // the header is enough
    peer.ExpectClose(1009);
}

TEST_F(WebSocketTest, SendBatching) {
    EchoServer server;
    server.SetSendBatching(true);
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer peer;
    ASSERT_TRUE(peer.Connect(server.port));
    std::string all = MakeRequest();
    for (int i = 0; i < 300; i++) {
        all += MakeFrame(TEXT, std::to_string(i));
    }
    peer.Send(all + MakeCloseFrame(1000));
    ASSERT_NE(peer.ReadHead(), "");
    for (int i = 0; i < 300; i++) {
        peer.Expect(TEXT, std::to_string(i));
    }
    peer.ExpectClose(1000);
}

TEST_F(WebSocketTest, SendToAll) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    EXPECT_EQ(server.SendTextToAll("nobody", 6), 0u);
    Peer handshaking; // must not get anything
    ASSERT_TRUE(handshaking.Connect(server.port));
    handshaking.Send("GET / HTTP/1.1\r\n");
    std::vector<std::unique_ptr<Peer>> peers;
    for (int i = 0; i < 10; i++) {
        peers.push_back(std::unique_ptr<Peer>(new Peer()));
        ASSERT_TRUE(peers.back()->Open(server.port));
    }
    ASSERT_TRUE(WaitFor([&] { return server.connected_cnt == 10; }));
    EXPECT_EQ(server.SendTextToAll("\xEC\x95\x88", 3), 10u);
    EXPECT_EQ(server.SendBinaryToAll("\xFF", 1), 10u);
    for (const std::unique_ptr<Peer>& peer : peers) {
        peer->Expect(TEXT, "\xEC\x95\x88");
        peer->Expect(BINARY, "\xFF");
    }
    // within a callback, as a chat server does
    server.on_message = [&](Context*, const std::string& message) {
        EXPECT_EQ(server.SendTextToAll(message.data(), message.length()), 5u);
    };
    peers.resize(5);
    ASSERT_TRUE(WaitFor([&] { return server.disconnected_cnt == 5; }));
    peers[0]->Send(MakeFrame(TEXT, "hello all"));
    for (const std::unique_ptr<Peer>& peer : peers) {
        peer->Expect(TEXT, "hello all");
    }
    handshaking.Send("Host: a\r\n\r\n");
    EXPECT_EQ(handshaking.ReadHead().compare(0, 13, "HTTP/1.1 426 "), 0);
}

// Several threads send to all while clients come and go.
TEST_F(WebSocketTest, SendToAllFromThreads) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    std::atomic<bool> is_stop {false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 2; i++) {
        threads.push_back(std::thread([&server, &is_stop, i] {
            const std::string text = MakePattern(i == 0 ? 10 : 2000);
            while (!is_stop) {
                server.SendTextToAll(text.data(), text.length());
                SleepMs(1);
            }
        }));
    }
    for (int i = 0; i < 4; i++) {
        threads.push_back(std::thread([&server] {
            for (int k = 0; k < 25; k++) {
                Peer peer;
                ASSERT_TRUE(peer.Open(server.port));
                peer.Send(MakeFrame(BINARY, "mine"));
                std::string payload;
                int opcode = TEXT;
                while ((opcode = peer.ReadFrame(&payload)) == TEXT) {
                    ASSERT_TRUE(payload == MakePattern(10) || payload == MakePattern(2000));
                }
                ASSERT_EQ(opcode, static_cast<int>(BINARY));
                ASSERT_EQ(payload, "mine");
                if (k % 2 == 0) {
                    peer.Send(MakeCloseFrame(1000));
                    while ((opcode = peer.ReadFrame(&payload)) == TEXT) {
                    }
                    ASSERT_EQ(opcode, static_cast<int>(CLOSE));
                    ASSERT_TRUE(peer.IsClosed()); // nothing follows the close frame
                }
            }
        }));
    }
    for (size_t i = 2; i < threads.size(); i++) {
        threads[i].join();
    }
    is_stop = true;
    threads[0].join();
    threads[1].join();
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 100; }));
    EXPECT_EQ(server.connected_cnt, 100);
}

// Pongs for a client that does not receive must not use memory without a limit.
TEST_F(WebSocketTest, SlowClient) {
    EchoServer server;
    server.SetMaxPendingSendSize(100000);
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer slow;
    ASSERT_TRUE(slow.Open(server.port));
    ASSERT_TRUE(WaitFor([&] { return server.connected_cnt == 1; }));
    const uint64_t slow_id = server.LastId();
    const std::string text = MakePattern(10000);
    size_t refused_cnt = 0;
    for (int i = 0; i < 5000 && refused_cnt < 10; i++) {
        refused_cnt += server.SendTextToAll(text.data(), text.length()) == 0 ? 1 : 0;
    }
    EXPECT_EQ(refused_cnt, 10u);
    std::string pings;
    for (int i = 0; i < 5000; i++) {
        pings += MakeFrame(PING, std::string(125, 'p'));
    }
    slow.Send(pings);
    CheckServing(server); // others are not affected
    size_t pending_size = 0;
    ASSERT_TRUE(server.GetPendingSendSizeById(slow_id, &pending_size));
    EXPECT_LE(pending_size, 100000u);
    // What it gets is still in the correct format.
    ASSERT_TRUE(server.CloseWebSocketById(slow_id));
    std::string payload;
    int opcode = TEXT;
    while ((opcode = slow.ReadFrame(&payload)) == TEXT || opcode == PONG) {
        ASSERT_TRUE(payload == text || payload == std::string(125, 'p'));
    }
}

////////////////////////////////////////////////////////////////////////////////
// closing
////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketTest, ClosedByClient) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    int closed_cnt = 0;
    const auto check = [&](const std::string& data, int code) {
        Peer peer;
        ASSERT_TRUE(peer.Open(server.port));
        // Nothing behind the close frame is used.
        peer.Send(MakeFrame(TEXT, "last") + data + MakeFrame(TEXT, "too late"));
        peer.Expect(TEXT, "last");
        peer.ExpectClose(code);
        peer.Close();
        closed_cnt++;
        EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == closed_cnt; }));
        EXPECT_EQ(server.message_cnt, closed_cnt);
    };
    check(MakeFrame(CLOSE, ""), 0);
    for (const int code : {1000, 1001, 1003, 1007, 1011, 1014, 3000, 4999}) {
        check(MakeCloseFrame(code, "\xEC\x95\x88"), code);
    }
    for (const int code : {0, 999, 1004, 1005, 1006, 1015, 1016, 2999, 5000, 65535}) {
        check(MakeCloseFrame(code), 1002);
    }
    check(MakeFrame(CLOSE, "\x03"), 1002);
    check(MakeCloseFrame(1000, "\xFF"), 1007);
    check(MakeFrame(TEXT, "not complete", false) + MakeCloseFrame(1000), 1000);
}

TEST_F(WebSocketTest, ClosedByServer) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer peer;
    ASSERT_TRUE(peer.Open(server.port));
    ASSERT_TRUE(WaitFor([&] { return server.connected_cnt == 1; }));
    const uint64_t id = server.LastId();
    for (const int code : {0, 999, 1005, 1006, 1015, 2000, 5000, 66536}) {
        EXPECT_FALSE(server.CloseWebSocketById(id, code)) << code;
    }
    EXPECT_FALSE(server.CloseWebSocketById(id, 1000, std::string(124, 'a')));
    EXPECT_FALSE(server.CloseWebSocketById(id, 1000, "\xBE\xC8"));

    const std::string large = MakePattern(3000000); // it is still waiting
    EXPECT_TRUE(server.SendTextById(id, large.data(), large.length()));
    EXPECT_TRUE(server.CloseWebSocketById(id, 4000, std::string(123, 'a')));
    EXPECT_FALSE(server.SendTextById(id, "late", 4));
    EXPECT_FALSE(server.SendPingById(id));
    EXPECT_EQ(server.SendTextToAll("late", 4), 0u);
    peer.Expect(TEXT, large);
    peer.Send(MakeFrame(TEXT, "late"));
    peer.ExpectClose(4000, std::string(123, 'a'));
    peer.Send(MakeCloseFrame(4000));
    EXPECT_EQ(server.disconnected_cnt, 0);
    peer.Close();
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 1; }));
    EXPECT_EQ(server.message_cnt, 0);
    EXPECT_FALSE(server.CloseWebSocketById(id));
    CheckServing(server);
}

TEST_F(WebSocketTest, CloseWithinCallbacks) {
    EchoServer server;
    server.on_message = [&](Context* ctx_ptr, const std::string& message) {
        if (message == "close") {
            EXPECT_TRUE(server.SendText(ctx_ptr, "bye", 3));
            EXPECT_TRUE(server.CloseWebSocketById(ctx_ptr->connection_id, 1001, "why"));
            EXPECT_FALSE(server.SendText(ctx_ptr, "late", 4));
        } else {
            EXPECT_TRUE(server.DisconnectById(ctx_ptr->connection_id));
        }
    };
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    Peer peer;
    ASSERT_TRUE(peer.Open(server.port));
    peer.Send(MakeFrame(TEXT, "close") + MakeFrame(TEXT, "not used"));
    peer.Expect(TEXT, "bye");
    peer.ExpectClose(1001, "why");
    ASSERT_TRUE(peer.Open(server.port));
    peer.Send(MakeFrame(TEXT, "disconnect") + MakeFrame(TEXT, "not used"));
    std::string payload;
    EXPECT_EQ(peer.ReadFrame(&payload), -1); // at once, without a close frame
    peer.Close();
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 2; }));
    EXPECT_EQ(server.message_cnt, 2);

    server.on_connected = [&](Context* ctx_ptr) {
        EXPECT_TRUE(server.CloseWebSocketById(ctx_ptr->connection_id));
    };
    ASSERT_TRUE(peer.Connect(server.port));
    peer.Send(MakeRequest() + MakeFrame(TEXT, "not used"));
    ASSERT_NE(peer.ReadHead(), "");
    peer.ExpectClose(1000);
    EXPECT_EQ(server.message_cnt, 2);
}

////////////////////////////////////////////////////////////////////////////////
TEST_F(WebSocketTest, Composition) {
    ASockWebSocketServer server;
    std::atomic<int> disconnected_cnt {0};
    std::atomic<int> pong_cnt {0};
    EXPECT_FALSE(server.SetCbOnWebSocketRequest(nullptr));
    EXPECT_FALSE(server.SetCbOnRecvedPong(nullptr));
    ASSERT_TRUE(server.SetCbOnWebSocketRequest([](Context*, const WebSocketRequest& request) {
        return request.path == "/ok";
    }));
    ASSERT_TRUE(server.SetCbOnClientConnected([&](Context* ctx_ptr) {
        server.SendText(ctx_ptr, "welcome", 7);
        server.SendPingById(ctx_ptr->connection_id);
    }));
    ASSERT_TRUE(server.SetCbOnClientDisconnected([&](Context*) { disconnected_cnt++; }));
    ASSERT_TRUE(server.SetCbOnRecvedPong([&](Context*) { pong_cnt++; }));
    ASSERT_TRUE(server.SetCbOnRecvedCompletePacket(
        [&](Context* ctx_ptr, const char* data, size_t len) {
            return server.SendText(ctx_ptr, data, len);
        }));
    const int port = NextPort();
    ASSERT_TRUE(server.RunWebSocketServer(LOCAL_IP, port)) << server.GetLastErrMsg();
    Peer peer;
    EXPECT_FALSE(peer.Open(port, "/other"));
    ASSERT_TRUE(peer.Open(port, "/ok"));
    peer.Expect(TEXT, "welcome");
    peer.Expect(PING, "");
    peer.Send(MakeFrame(PONG, "") + MakeFrame(TEXT, "hi"));
    peer.Expect(TEXT, "hi");
    EXPECT_EQ(pong_cnt, 1);
    peer.Close();
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }));
    server.StopServer();
}

// The Contexts are used again : nothing of a former client may be left.
TEST_F(WebSocketTest, ManyClients) {
    EchoServer server;
    ASSERT_TRUE(server.Run()) << server.GetLastErrMsg();
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; i++) {
        threads.push_back(std::thread([&server, i] {
            for (int k = 0; k < 40; k++) {
                Peer peer;
                ASSERT_TRUE(peer.Open(server.port));
                const std::string text = std::to_string(i) + "." + std::to_string(k);
                peer.Send(MakeFrame(TEXT, text));
                peer.Expect(TEXT, text);
                // leave something incomplete behind
                peer.Send(k % 3 == 0 ? MakeFrame(TEXT, "a", false) :
                         (k % 3 == 1 ? std::string("\x81") : MakeFrame(TEXT, "abc").substr(0, 7)));
            }
        }));
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    EXPECT_TRUE(WaitFor([&] { return server.disconnected_cnt == 320; }));
    EXPECT_EQ(server.message_cnt, 320);
    EXPECT_EQ(server.GetCountOfClients(), 0);
}

} // namespace
