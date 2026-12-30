/******************************************************************************
MIT License

Copyright (c) 2026 jung hyun, ko

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
 *****************************************************************************/

#ifndef ASOCKWEBSOCKETCLIENTBASE_HPP
#define ASOCKWEBSOCKETCLIENTBASE_HPP

// What the public WebSocket client classes have in common, see asock_websocket.hpp for the frames.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <utility>
#include <vector>
#include "asock_websocket.hpp"
#include "../asock_tcp_client.hpp"

namespace asock {
/// @cond INTERNAL
//-----------------------------------------------------------------------------
// ws://host:port/path?query
struct WebSocketUrl {
    bool        is_tls {false}; // wss://
    std::string host; // IPv6 : without brackets
    int         port {0};
    std::string path; // with the query

    // returns false if it is invalid. User names and fragments are not supported.
    bool Parse(const std::string& url) {
        for (const char ch : url) {
            if (static_cast<unsigned char>(ch) <= 0x20 || static_cast<unsigned char>(ch) >= 0x7F) {
                return false; // must be percent-encoded
            }
        }
        const size_t scheme_end = url.find("://");
        const std::string scheme = ToLowerAscii(url.substr(0, scheme_end));
        if (scheme_end == std::string::npos || (scheme != "ws" && scheme != "wss") ||
            url.find('#') != std::string::npos) {
            return false;
        }
        is_tls = scheme == "wss";
        const size_t host_begin = scheme_end + 3;
        const size_t host_end = (std::min)(url.find_first_of("/?", host_begin), url.length());
        path = url.substr(host_end);
        if (path.empty() || path[0] == '?') {
            path = "/" + path;
        }
        const std::string address = url.substr(host_begin, host_end - host_begin);
        size_t port_begin = address.find(':');
        host = address.substr(0, port_begin);
        if (!address.empty() && address[0] == '[') {
            const size_t bracket = address.find(']');
            host = address.substr(1, bracket == std::string::npos ? 0 : bracket - 1);
            port_begin = bracket + 1;
            const size_t zone = host.find("%25"); // the network interface, for example %25eth0
            if (zone != std::string::npos) {
                host.erase(zone + 1, 2);
            }
        }
        return !host.empty() && host.find('@') == std::string::npos &&
               address.find('@') == std::string::npos &&
               ParsePort(port_begin < address.length() ? address.substr(port_begin) : "");
    }
    // The value of the header "Host"
    std::string GetHostHeader() const {
        std::string value = host;
        if (host.find(':') != std::string::npos) {
            value = "[" + host.substr(0, host.find('%')) + "]";
        }
        return port == GetDefaultPort() ? value : value + ":" + std::to_string(port);
    }

private :
    int GetDefaultPort() const { return is_tls ? 443 : 80; }

    // text : empty, or a colon and the number
    bool ParsePort(const std::string& text) {
        port = GetDefaultPort();
        if (text.empty() || text == ":") {
            return true;
        }
        if (text[0] != ':' || text.length() > 6 ||
            text.find_first_not_of("0123456789", 1) != std::string::npos) {
            return false;
        }
        port = std::stoi(text.substr(1));
        return port >= 1 && port <= 65535;
    }
};

//-----------------------------------------------------------------------------
// The response of the server to the request of a client.
struct WebSocketResponse {
    std::string protocol; // the subprotocol that the server has chosen

    // head : the status line and the headers, every line ends with \r\n
    // returns why the connection can not be used, empty if it is valid
    std::string Parse(const std::string& head, const std::string& accept_key,
                      const std::vector<std::string>& offered_protocols) {
        const size_t line_end = head.find("\r\n");
        const std::string line = head.substr(0, line_end);
        if (line.compare(0, 5, "HTTP/") != 0 || HasInvalidHttpCharacter(head)) {
            return "the response is not HTTP";
        }
        if (line != "HTTP/1.1 101" && line.compare(0, 13, "HTTP/1.1 101 ") != 0) {
            return line.substr(0, MAX_LINE_LEN); // for example "HTTP/1.1 401 Unauthorized"
        }
        HttpHeaders headers;
        if (!ParseHttpHeaders(head, line_end + 2, &headers)) {
            return "a header of the response is invalid";
        }
        if (!HasHttpHeaderItem(headers, "Upgrade", "websocket") ||
            !HasHttpHeaderItem(headers, "Connection", "upgrade") ||
            GetHttpHeader(headers, "Sec-WebSocket-Accept") != accept_key) {
            return "the response is not from a WebSocket server";
        }
        if (!GetHttpHeader(headers, "Sec-WebSocket-Extensions").empty()) {
            return "the server uses an extension that was not offered";
        }
        protocol = GetHttpHeader(headers, "Sec-WebSocket-Protocol");
        if (!protocol.empty() && std::find(offered_protocols.begin(), offered_protocols.end(),
                                           protocol) == offered_protocols.end()) {
            return "the server uses a protocol that was not offered";
        }
        return "";
    }

private :
    static const size_t MAX_LINE_LEN = 200;
};
/// @endcond

////////////////////////////////////////////////////////////////////////////////
/// What ASockWebSocketClient and ASockTlsWebSocketClient have in common.
/// The callbacks are the same as for the other clients :
///  - OnConnectedToServer() is invoked after the handshake of WebSocket is completed.
///  - OnRecvedCompleteData() gets every complete message, see IsTextMessage().
///  - OnDisconnectedFromServer() : GetWebSocketCloseCode() tells why the server has closed the
///    connection.
///
/// Send with SendTextToServer() or SendBinaryToServer(). SendToServer() and the functions of the
/// raw mode can not be used : they would destroy the format. Files can not be sent.
/// These are done for you : answering pings, joining fragmented messages, checking UTF-8, and the
/// closing handshake. If the server violates the protocol, the connection is closed.
/// SetAutoReconnect(), SetMaxPendingSendSize() and SetSendBatching() work as usual.
/// Disconnect() does not wait for the server, but it tells the server (close code 1000), if that
/// is possible at once.
template <typename TcpClient>
class ASockWebSocketClientBase : public TcpClient {
public :
    /// @cond INTERNAL
    ASockWebSocketClientBase() {
        this->is_raw_mode_ = true;
        this->is_websocket_ = true;
        this->max_packet_len_ = MAX_PROTOCOL_DATA_LEN; // see SetMaxPacketLen() of this class
    }
    /// @endcond
    /// Disconnects from the server.
    /// In case of inheritance usage, call Disconnect() before your object is destroyed : your
    /// overrides are already gone when this is executed.
    virtual ~ASockWebSocketClientBase() {
        this->Disconnect(); // the thread uses the members of this class
    }

    //-------------------------------------------------------------------------
    /// Sends a text message to the server.
    /// Can be called by any thread, also within the callbacks. Does not wait : what the system
    /// can not take now is sent later, in the same order.
    /// @param data_ptr  your text, it must be UTF-8. It is copied.
    /// @param len       length of your text in bytes
    /// @return false if not connected, if the text is not valid UTF-8 (the server would close the
    ///         connection), if it is larger than SetMaxPacketLen(), or if too much data is waiting
    ///         (see SetMaxPendingSendSize()). true does not mean that the server received it.
    bool SendTextToServer(const char* data_ptr, size_t len) {
        return IsValidMessage(WEBSOCKET_TEXT, data_ptr, len) &&
               SendFrame(WEBSOCKET_TEXT, data_ptr, len);
    }
    /// Sends a binary message to the server, see SendTextToServer(). It may contain any bytes.
    /// @return false in the same cases as SendTextToServer()
    bool SendBinaryToServer(const char* data_ptr, size_t len) {
        return IsValidMessage(WEBSOCKET_BINARY, data_ptr, len) &&
               SendFrame(WEBSOCKET_BINARY, data_ptr, len);
    }

    //-------------------------------------------------------------------------
    /// Is the message that OnRecvedCompleteData() was given a text?
    /// Call this only within that callback.
    /// @return true : it is valid UTF-8. false : the server sent a binary message.
    bool IsTextMessage(Context* ctx_ptr) const {
        return ctx_ptr->websocket != nullptr && ctx_ptr->websocket->reader.IsText();
    }

    //-------------------------------------------------------------------------
    /// Sends a ping to the server. It answers automatically, then OnRecvedPong() is invoked.
    /// To do this regularly, use SetAutoPing().
    /// Can be called by any thread, also within the callbacks.
    /// @return false if not connected, or if too much data is waiting
    bool SendPingToServer() {
        return SendFrame(WEBSOCKET_PING, nullptr, 0);
    }
    /// Sends a ping every interval_secs seconds. Off by default.
    ///  - It keeps the connection alive : many proxies close it if nothing is sent for about a
    ///    minute.
    ///  - It finds out that the connection is lost : if nothing at all has arrived until the next
    ///    ping, the connection is closed. OnDisconnectedFromServer() is invoked, and
    ///    SetAutoReconnect() connects again.
    ///
    /// Do not choose a very short time : the answer can not come before the server has received
    /// everything that you have sent before the ping.
    /// Call this before connecting.
    /// @param interval_secs  for example 30. 0 : off
    /// @return false if interval_secs is negative
    bool SetAutoPing(int interval_secs) {
        if (interval_secs < 0) {
            this->err_msg_ = "ping interval is invalid";
            return false;
        }
        auto_ping_secs_ = interval_secs;
        return true;
    }

    //-------------------------------------------------------------------------
    /// Closes the connection after everything was sent that is waiting.
    /// The server gets the code and the reason. Disconnect() does not wait : what is still
    /// waiting to be sent is dropped.
    /// Can be called by any thread, also within the callbacks.
    /// Returns without waiting. From now on nothing more can be sent, and no more messages are
    /// given to you. OnDisconnectedFromServer() is invoked when the server has closed the
    /// connection too, or if it does not do that within 10 seconds after everything was given to
    /// the system. Until then, IsConnected() returns true. SetAutoReconnect() does not connect
    /// again after that.
    /// @param code    1000 : normal. 3000 ~ 4999 : your own. See RFC 6455 7.4 for the others.
    /// @param reason  UTF-8, up to 123 bytes
    /// @return false if not connected, or if the code or the reason is invalid. If you want to stop
    ///         SetAutoReconnect() while it tries to connect, use Disconnect().
    bool CloseWebSocket(int code = 1000, const std::string& reason = "") {
        if (!IsValidWebSocketCloseCode(code) || reason.length() > MAX_WEBSOCKET_CONTROL_LEN - 2 ||
            !IsValidUtf8(reason.data(), reason.length())) {
            this->err_msg_ = "websocket error [the code or the reason for closing is invalid]";
            return false;
        }
        if (!this->IsConnected()) {
            this->err_msg_ = "not connected";
            return false;
        }
        this->is_stop_requested_ = true; // do not connect again
        SendCloseFrame(code, reason);
        return true;
    }
    /// Why has the server closed the connection? Call this in OnDisconnectedFromServer() or later.
    /// It is valid until the client connects again.
    /// @return The code that the server sent, for example 1000 (normal), 1001 (the server is shut
    ///         down) or 4000 ~ 4999 (defined by the server). 1005 : the server gave no code.
    ///         1006 : the connection was lost, or was not closed as WebSocket demands.
    int GetWebSocketCloseCode() const {
        std::lock_guard<std::mutex> lock(state_lock_);
        return close_code_;
    }
    /// The text that the server sent with GetWebSocketCloseCode(). It is valid UTF-8.
    /// @return empty if there is none
    std::string GetWebSocketCloseReason() const {
        std::lock_guard<std::mutex> lock(state_lock_);
        return close_reason_;
    }

    //-------------------------------------------------------------------------
    /// Upper limit of the length of one message, for send and receive.
    /// If the server sends a larger one, the connection is closed.
    /// Call this before connecting.
    /// @param max_packet_len  1 ~ MAX_PROTOCOL_DATA_LEN - 14. Default : DEFAULT_MAX_PACKET_LEN
    /// @return false if max_packet_len is invalid
    bool SetMaxPacketLen(size_t max_packet_len) {
        if (max_packet_len == 0 ||
            max_packet_len > MAX_PROTOCOL_DATA_LEN - MAX_WEBSOCKET_HEADER_LEN -
                             WEBSOCKET_MASK_LEN) {
            this->err_msg_ = "max packet length is invalid";
            return false;
        }
        max_message_len_ = max_packet_len;
        return true;
    }

    //-------------------------------------------------------------------------
    /// Adds a header to the request for connecting, for example "Authorization", "Cookie" or
    /// "Origin". If there is already one with this name, it is replaced.
    /// Can be called by any thread. It is used from the next connection on : if a token expires,
    /// you can set the new one in OnDisconnectedFromServer(), before SetAutoReconnect() connects
    /// again.
    /// @param name   upper and lower case are the same. Not the ones that the handshake itself
    ///        needs, for example "Host" or "Upgrade"
    /// @param value  empty : removes the header
    /// @return false if the name or the value is invalid
    bool SetWebSocketHeader(const std::string& name, const std::string& value) {
        const std::string lower_name = ToLowerAscii(name);
        if (!IsHttpToken(name) || IsReservedHeader(lower_name) ||
            value.find_first_of("\r\n") != std::string::npos || HasInvalidHttpCharacter(value)) {
            this->err_msg_ = "websocket error [the name or the value of a header is invalid]";
            return false;
        }
        std::lock_guard<std::mutex> lock(state_lock_);
        for (size_t i = 0; i < headers_.size(); i++) {
            if (ToLowerAscii(headers_[i].first) == lower_name) {
                headers_.erase(headers_.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
        }
        if (!value.empty()) {
            headers_.push_back(std::make_pair(name, value));
        }
        return true;
    }

    //-------------------------------------------------------------------------
    /// The subprotocols that you support, for example {"mqtt"}, the best one first. None by
    /// default. The server chooses one of them, see GetWebSocketProtocol().
    /// Call this before connecting.
    /// @return false if a name is invalid
    bool SetWebSocketProtocols(std::vector<std::string> protocols) {
        for (const std::string& protocol : protocols) {
            if (!IsHttpToken(protocol)) {
                this->err_msg_ = "websocket error [the name of a protocol is invalid]";
                return false;
            }
        }
        std::lock_guard<std::mutex> lock(state_lock_);
        protocols_ = std::move(protocols);
        return true;
    }
    /// The subprotocol that the server has chosen, also within OnConnectedToServer().
    /// @return empty : the server uses none. If you need one, call CloseWebSocket() then.
    std::string GetWebSocketProtocol() const {
        std::lock_guard<std::mutex> lock(state_lock_);
        return chosen_protocol_;
    }

    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for pongs.
    /// It is invoked instead of OnRecvedPong(), see there for the details.
    /// Call this before connecting.
    /// @return false if cb is null
    bool SetCbOnRecvedPong(std::function<void()> cb) {
        if (cb == nullptr) {
            this->err_msg_ = "callback is null";
            return false;
        }
        cb_on_recved_pong_ = cb;
        return true;
    }

private :
    /// Inheritance usage : override this to be notified when the server has answered a ping, see
    /// SendPingToServer() and SetAutoPing().
    virtual void OnRecvedPong() {}

    /// @cond INTERNAL
    // These would destroy the format.
    using TcpClient::SendToServer;     // use SendTextToServer(), SendBinaryToServer()
    using TcpClient::SendFileToServer;
    using TcpClient::SetRawMode;
    using TcpClient::SetPacketDelimiter;
    using TcpClient::SetPacketLengthField;
    using TcpClient::SetCbOnRecvedRawData;

    using Clock = std::chrono::steady_clock;
    // Both sides have said that this is the end : the server must close the connection now.
    static const int CLOSED_WAIT_SECS = 2;
    struct Mask {
        unsigned char bytes[WEBSOCKET_MASK_LEN];
    };

    size_t             max_message_len_ {DEFAULT_MAX_PACKET_LEN}; // see SetMaxPacketLen()
    std::atomic<int>   auto_ping_secs_ {0}; // see SetAutoPing()
    std::function<void()> cb_on_recved_pong_ {nullptr}; // nullptr : OnRecvedPong() is invoked
    std::mutex         random_lock_;
    std::random_device random_; // needs random_lock_

    mutable std::mutex state_lock_; // for the following ones
    std::vector<std::pair<std::string, std::string>> headers_; // see SetWebSocketHeader()
    std::vector<std::string> protocols_; // see SetWebSocketProtocols()
    std::string        chosen_protocol_;
    int                close_code_ {WEBSOCKET_CLOSE_ABNORMAL};
    std::string        close_reason_;

    std::mutex         frame_lock_; // nothing is sent behind a close frame
    std::atomic<bool>  is_close_sent_ {false}; // or it was refused, because too much is waiting
    std::atomic<bool>  is_close_refused_ {false};

    // These belong to the connection. Used by the client thread only.
    std::string              accept_key_; // the answer to the key that was sent
    std::vector<std::string> offered_protocols_;
    bool               is_read_end_ {false}; // the rest of the received data is not used
    Clock::time_point  close_start_; // see CheckWebSocketTime()
    Clock::time_point  next_ping_time_;
    bool               is_answer_missing_ {false}; // nothing has arrived since the last ping
    bool               is_last_chance_ {false};
    size_t             last_pending_size_ {0};

protected :
    int                close_timeout_secs_ {10}; // see CloseWebSocket()
    WebSocketUrl       url_; // only changed while there is no client thread

    //-------------------------------------------------------------------------
    // Must be called before connecting. The former connection is released.
    // returns false if the url is not usable, or if this is called within a callback
    bool SetUrl(const std::string& url, bool is_tls) {
        WebSocketUrl parsed;
        if (!parsed.Parse(url)) {
            this->err_msg_ = "websocket error [the url is invalid, it must look like "
                             "ws://host:port/path]";
            return false;
        }
        if (parsed.is_tls != is_tls) {
            this->err_msg_ = is_tls ?
                "websocket error [ASockTlsWebSocketClient needs a url that begins with wss://]" :
                "websocket error [wss:// is encrypted, use ASockTlsWebSocketClient]";
            return false;
        }
        if (!this->PrepareConnect()) {
            return false;
        }
        url_ = parsed;
        return true;
    }

private :
    static bool IsReservedHeader(const std::string& lower_name) {
        return lower_name == "host" || lower_name == "upgrade" || lower_name == "connection" ||
               lower_name == "content-length" || lower_name == "transfer-encoding" ||
               lower_name.compare(0, 14, "sec-websocket-") == 0;
    }

    //-------------------------------------------------------------------------
    // Must be checked before a message is sent. Sets err_msg_ if it is invalid.
    bool IsValidMessage(ENUM_WEBSOCKET_OPCODE opcode, const char* data_ptr, size_t len) {
        if (len > max_message_len_ || (data_ptr == nullptr && len > 0)) {
            this->err_msg_ = "send error [invalid data or length : " + std::to_string(len) + "]";
            return false;
        }
        if (opcode == WEBSOCKET_TEXT && !IsValidUtf8(data_ptr, len)) {
            this->err_msg_ = "send error [the text is not valid UTF-8]";
            return false;
        }
        return true;
    }
    // Every frame needs a new one that nobody can predict, see RFC 6455 10.3. random_device gives
    // the random numbers of the system.
    Mask MakeMask() {
        std::lock_guard<std::mutex> lock(random_lock_);
        const uint32_t value = static_cast<uint32_t>(random_());
        Mask mask;
        memcpy(mask.bytes, &value, sizeof(mask.bytes));
        return mask;
    }
    bool SendFrame(ENUM_WEBSOCKET_OPCODE opcode, const char* data_ptr, size_t len) {
        const std::string frame = BuildWebSocketFrame(opcode, data_ptr, len, MakeMask().bytes);
        std::lock_guard<std::mutex> lock(frame_lock_);
        if (is_close_sent_) {
            this->err_msg_ = "not connected";
            return false;
        }
        return this->SendToServer(frame.data(), frame.length());
    }
    // Only the first one of a connection is sent. code 0 : without a code
    void SendCloseFrame(int code, const std::string& reason) {
        const std::string frame = BuildWebSocketCloseFrame(code, reason, MakeMask().bytes);
        std::lock_guard<std::mutex> lock(frame_lock_);
        if (!is_close_sent_) {
            is_close_refused_ = !this->SendToServer(frame.data(), frame.length());
            is_close_sent_ = true; // must be the last, see CheckWebSocketTime()
        }
    }

    //-------------------------------------------------------------------------
    // The handshake. See ASockClientBase for the functions that are overridden here.
    bool SendWebSocketRequest() override {
        {//lock scope
            std::lock_guard<std::mutex> lock(frame_lock_);
            is_close_sent_ = false;
            is_close_refused_ = false;
        }
        is_read_end_ = false;
        close_start_ = Clock::time_point();
        next_ping_time_ = Clock::now() + std::chrono::seconds(auto_ping_secs_);
        is_answer_missing_ = false;
        is_last_chance_ = false;
        last_pending_size_ = 0;
        this->client_ctx_.websocket = std::make_shared<WebSocketSession>(false);

        std::string key;
        for (int i = 0; i < 4; i++) {
            const Mask mask = MakeMask();
            key.append(reinterpret_cast<const char*>(mask.bytes), sizeof(mask.bytes));
        }
        key = EncodeBase64(key);
        accept_key_ = GetWebSocketAcceptKey(key);
        std::string request = "GET " + url_.path + " HTTP/1.1\r\n"
            "Host: " + url_.GetHostHeader() + "\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: " + key + "\r\n"
            "Sec-WebSocket-Version: 13\r\n";
        {//lock scope
            std::lock_guard<std::mutex> lock(state_lock_);
            close_code_ = WEBSOCKET_CLOSE_ABNORMAL;
            close_reason_.clear();
            chosen_protocol_.clear();
            offered_protocols_ = protocols_;
            for (size_t i = 0; i < protocols_.size(); i++) {
                request += (i == 0 ? "Sec-WebSocket-Protocol: " : ", ") + protocols_[i];
            }
            request += protocols_.empty() ? "" : "\r\n";
            for (const std::pair<std::string, std::string>& header : headers_) {
                request += header.first + ": " + header.second + "\r\n";
            }
        }
        request += "\r\n";
        return this->SendToServer(request.data(), request.length());
    }
    // returns how much was used : frames may follow the response.
    size_t HandleResponse(Context* ctx_ptr, const char* data_ptr, size_t len) {
        std::string& received = ctx_ptr->websocket->handshake;
        const size_t former_len = received.length();
        received.append(data_ptr, (std::min)(len, MAX_WEBSOCKET_REQUEST_LEN - former_len));
        const size_t head_end = received.find("\r\n\r\n", former_len < 3 ? 0 : former_len - 3);
        if (head_end == std::string::npos) {
            if (received.length() == MAX_WEBSOCKET_REQUEST_LEN) {
                RefuseResponse(ctx_ptr, "the response is too large");
            }
            return len;
        }
        WebSocketResponse response;
        const std::string error = response.Parse(received.substr(0, head_end + 2), accept_key_,
                                                 offered_protocols_);
        std::string().swap(received); // not necessary any more
        if (!error.empty()) {
            RefuseResponse(ctx_ptr, error);
            return len;
        }
        {//lock scope
            std::lock_guard<std::mutex> lock(state_lock_);
            chosen_protocol_ = response.protocol;
        }
        this->CompleteWebSocketHandshake();
        return head_end + 4 - former_len;
    }
    void RefuseResponse(Context* ctx_ptr, const std::string& reason) {
        this->SetCloseReason(ctx_ptr, ASOCK_WHERE, "websocket handshake error [" + reason + "]");
        ctx_ptr->is_disconnect_requested = true;
    }

    //-------------------------------------------------------------------------
    // Everything is used at once : the session keeps what is not complete.
    size_t OnRecvedRawData(Context* ctx_ptr, const char* const data_ptr, size_t len) final {
        if (ctx_ptr->is_ws_handshaking) {
            return HandleResponse(ctx_ptr, data_ptr, len);
        }
        is_answer_missing_ = false;
        is_last_chance_ = false;
        WebSocketReader& reader = ctx_ptr->websocket->reader;
        size_t pos = 0;
        while (pos < len && !is_read_end_ && ctx_ptr->is_connected) {
            size_t used_len = 0;
            const ENUM_WEBSOCKET_EVENT event =
                reader.Read(data_ptr + pos, len - pos, max_message_len_, &used_len);
            pos += used_len;
            if (event == WEBSOCKET_EVENT_NEED_MORE) {
                break;
            }
            HandleEvent(ctx_ptr, event);
        }
        return len;
    }
    // After CloseWebSocket(), only the close frame of the server is interesting.
    void HandleEvent(Context* ctx_ptr, ENUM_WEBSOCKET_EVENT event) {
        WebSocketReader& reader = ctx_ptr->websocket->reader;
        switch (event) {
        case WEBSOCKET_EVENT_MESSAGE :
            if (!is_close_sent_) {
                this->GiveCompleteData(ctx_ptr, reader.GetMessageData().data(),
                                       reader.GetMessageData().length());
            }
            // do not keep the memory of a big message
            reader.ReleaseMessage(this->max_data_len_);
            break;
        case WEBSOCKET_EVENT_PING :
            // If too much data is waiting, it is dropped : the server sees that data arrives.
            if (!is_close_sent_) {
                SendFrame(WEBSOCKET_PONG, reader.GetControlData().data(),
                          reader.GetControlData().length());
            }
            break;
        case WEBSOCKET_EVENT_PONG :
            if (is_close_sent_) {
                break;
            }
            if (cb_on_recved_pong_ != nullptr) {
                cb_on_recved_pong_();
            } else {
                OnRecvedPong();
            }
            break;
        case WEBSOCKET_EVENT_CLOSE : { // the answer has the same code
            const int code = reader.GetCloseCode();
            {//lock scope
                std::lock_guard<std::mutex> lock(state_lock_);
                close_code_ = code != 0 ? code : WEBSOCKET_CLOSE_NO_CODE;
                close_reason_ = reader.GetCloseReason();
            }
            EndReading(code);
            break;
        }
        default : // WEBSOCKET_EVENT_FAILED
            this->SetCloseReason(ctx_ptr, ASOCK_WHERE, "websocket error [closed with code " +
                                 std::to_string(reader.GetCloseCode()) + "]");
            EndReading(reader.GetCloseCode());
            break;
        }
    }
    void EndReading(int code) {
        is_read_end_ = true;
        close_start_ = Clock::now();
        SendCloseFrame(code, "");
    }

    //-------------------------------------------------------------------------
    // Closing : the server closes the connection first, as RFC 6455 recommends. If it does not do
    // that in time, false is returned.
    bool CheckWebSocketTime() override {
        const Clock::time_point now = Clock::now();
        if (!is_close_sent_) {
            return CheckPing(now);
        }
        if (!is_read_end_) {
            if (this->client_ctx_.pending_send_size != 0) {
                return true; // the close frame is waiting, too
            }
            if (is_close_refused_) {
                return false;
            }
            if (close_start_ == Clock::time_point()) {
                close_start_ = now;
            }
        }
        return now - close_start_ <
               std::chrono::seconds(is_read_end_ ? static_cast<int>(CLOSED_WAIT_SECS) :
                                                   close_timeout_secs_);
    }
    // See SetAutoPing(). returns false if the connection is lost
    bool CheckPing(const Clock::time_point& now) {
        if (auto_ping_secs_ == 0) {
            return true;
        }
        // The server receives a lot of data, the ping is still behind it.
        const size_t pending_size = this->client_ctx_.pending_send_size;
        if (pending_size < last_pending_size_) {
            is_answer_missing_ = false;
            is_last_chance_ = false;
        }
        last_pending_size_ = pending_size;
        if (now < next_ping_time_) {
            return true;
        }
        if (is_answer_missing_ && is_last_chance_) {
            this->SetCloseReason(&this->client_ctx_, ASOCK_WHERE,
                                 "websocket error [the server does not answer the ping]");
            return false;
        }
        if (is_answer_missing_) {
            // A little more time : the answer may be on the way, for example if the computer was
            // suspended.
            is_last_chance_ = true;
            next_ping_time_ = now + std::chrono::seconds(1);
            return true;
        }
        next_ping_time_ = now + std::chrono::seconds(auto_ping_secs_);
        is_answer_missing_ = true;
        SendPingToServer();
        return true;
    }

    //-------------------------------------------------------------------------
    // Disconnect() was called.
    void EndWebSocket() override {
        const std::string frame = BuildWebSocketCloseFrame(1000, "", MakeMask().bytes);
        std::lock_guard<std::mutex> lock(frame_lock_);
        if (!is_close_sent_) {
            is_close_sent_ = true;
            this->SendBeforeClosing(frame);
        }
    }
    /// @endcond
};
} //namespace
#endif
