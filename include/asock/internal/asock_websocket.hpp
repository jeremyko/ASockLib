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

#ifndef ASOCKWEBSOCKET_HPP
#define ASOCKWEBSOCKET_HPP

// WebSocket (RFC 6455) on top of the raw mode : the handshake, the frames, and what the public
// server classes have in common. Extensions (compression) are not supported.
// For the client classes, see asock_websocket_client.hpp.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "../asock_tcp_server.hpp"

namespace asock {
/// @cond INTERNAL
// The request of a client must not be larger than this. Browsers send cookies with it.
const size_t MAX_WEBSOCKET_REQUEST_LEN = 16 * 1024;
// The largest header of a frame that a server sends. A client adds the mask.
const size_t MAX_WEBSOCKET_HEADER_LEN = 10;
const size_t WEBSOCKET_MASK_LEN = 4;
// The payload of ping, pong and close.
const size_t MAX_WEBSOCKET_CONTROL_LEN = 125;

typedef enum _ENUM_WEBSOCKET_OPCODE_ {
    WEBSOCKET_CONTINUATION = 0x0 ,
    WEBSOCKET_TEXT         = 0x1 ,
    WEBSOCKET_BINARY       = 0x2 ,
    WEBSOCKET_CLOSE        = 0x8 ,
    WEBSOCKET_PING         = 0x9 ,
    WEBSOCKET_PONG         = 0xA
} ENUM_WEBSOCKET_OPCODE ;

// The reasons for closing a connection that are used here, see RFC 6455 7.4.1.
const int WEBSOCKET_CLOSE_PROTOCOL_ERROR = 1002;
const int WEBSOCKET_CLOSE_NO_CODE        = 1005; // never sent, only told to the user
const int WEBSOCKET_CLOSE_ABNORMAL       = 1006; // the same
const int WEBSOCKET_CLOSE_INVALID_TEXT   = 1007;
const int WEBSOCKET_CLOSE_TOO_LARGE      = 1009;

//-----------------------------------------------------------------------------
// Codes that a close frame may contain. 1004, 1005, 1006 and 1015 are reserved.
inline bool IsValidWebSocketCloseCode(int code) {
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) ||
           (code >= 3000 && code <= 4999);
}

//-----------------------------------------------------------------------------
// The handshake needs it to show that the server knows WebSocket. This is not for security.
// returns 20 bytes
inline std::string Sha1(const std::string& data) {
    std::string padded = data;
    padded += static_cast<char>(0x80);
    padded.append((64 + 56 - padded.length() % 64) % 64, '\0');
    const uint64_t bit_cnt = static_cast<uint64_t>(data.length()) * 8;
    for (int shift = 56; shift >= 0; shift -= 8) {
        padded += static_cast<char>((bit_cnt >> shift) & 0xFF);
    }
    const auto rotate = [](uint32_t value, int cnt) {
        return (value << cnt) | (value >> (32 - cnt));
    };
    uint32_t hash[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    for (size_t pos = 0; pos < padded.length(); pos += 64) {
        uint32_t words[80];
        for (int i = 0; i < 16; i++) {
            words[i] = static_cast<uint32_t>(ParseHeader(&padded[pos + i * 4])); // big endian
        }
        for (int i = 16; i < 80; i++) {
            words[i] = rotate(words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16], 1);
        }
        uint32_t a = hash[0], b = hash[1], c = hash[2], d = hash[3], e = hash[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f = 0;
            uint32_t k = 0;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            const uint32_t next = rotate(a, 5) + f + e + k + words[i];
            e = d;
            d = c;
            c = rotate(b, 30);
            b = a;
            a = next;
        }
        hash[0] += a;
        hash[1] += b;
        hash[2] += c;
        hash[3] += d;
        hash[4] += e;
    }
    std::string result;
    for (const uint32_t value : hash) {
        for (int shift = 24; shift >= 0; shift -= 8) {
            result += static_cast<char>((value >> shift) & 0xFF);
        }
    }
    return result;
}

//-----------------------------------------------------------------------------
inline const char* Base64Chars() {
    return "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
}
inline std::string EncodeBase64(const std::string& data) {
    std::string result;
    for (size_t pos = 0; pos < data.length(); pos += 3) {
        uint32_t bits = 0;
        for (size_t i = 0; i < 3; i++) {
            const char ch = pos + i < data.length() ? data[pos + i] : '\0';
            bits = (bits << 8) | static_cast<unsigned char>(ch);
        }
        for (size_t i = 0; i < 4; i++) {
            result += pos + i > data.length() ? '=' : Base64Chars()[(bits >> (18 - i * 6)) & 0x3F];
        }
    }
    return result;
}

//-----------------------------------------------------------------------------
// The value of Sec-WebSocket-Key : 16 bytes in base64
inline bool IsValidWebSocketKey(const std::string& key) {
    return key.length() == 24 && key.find_first_not_of(Base64Chars()) == 22 &&
           key.compare(22, 2, "==") == 0;
}
// The value of Sec-WebSocket-Accept
inline std::string GetWebSocketAcceptKey(const std::string& key) {
    return EncodeBase64(Sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
}

//-----------------------------------------------------------------------------
// Text messages must be valid UTF-8. The text may be given piece by piece.
class Utf8Checker {
public :
    // returns false if the text is invalid, whatever follows
    bool Check(const char* data, size_t len) {
        size_t pos = 0;
        while (pos < len) {
            const unsigned char byte = static_cast<unsigned char>(data[pos]);
            if (rest_cnt_ > 0) {
                if (byte < min_ || byte > max_) {
                    return false;
                }
                rest_cnt_--;
                min_ = 0x80;
                max_ = 0xBF;
                pos++;
            } else if (byte < 0x80) {
                pos++;
                uint64_t bytes = 0; // most texts are ASCII : 8 bytes at once
                while (pos + sizeof(bytes) <= len) {
                    memcpy(&bytes, data + pos, sizeof(bytes));
                    if ((bytes & 0x8080808080808080ULL) != 0) {
                        break;
                    }
                    pos += sizeof(bytes);
                }
            } else if (!BeginCharacter(byte)) {
                return false;
            } else {
                pos++;
            }
        }
        return true;
    }
    // false : the last character is not complete
    bool IsComplete() const {
        return rest_cnt_ == 0;
    }
private :
    // The range of the second byte excludes characters that are encoded longer than necessary,
    // surrogates, and everything above U+10FFFF.
    bool BeginCharacter(unsigned char byte) {
        if (byte >= 0xC2 && byte <= 0xDF) {
            rest_cnt_ = 1;
        } else if (byte >= 0xE0 && byte <= 0xEF) {
            rest_cnt_ = 2;
            min_ = byte == 0xE0 ? 0xA0 : 0x80;
            max_ = byte == 0xED ? 0x9F : 0xBF;
        } else if (byte >= 0xF0 && byte <= 0xF4) {
            rest_cnt_ = 3;
            min_ = byte == 0xF0 ? 0x90 : 0x80;
            max_ = byte == 0xF4 ? 0x8F : 0xBF;
        } else {
            return false;
        }
        return true;
    }
    int           rest_cnt_ {0}; // so many bytes of this character are missing
    unsigned char min_ {0x80};   // the range of the next one
    unsigned char max_ {0xBF};
};

inline bool IsValidUtf8(const char* data, size_t len) {
    Utf8Checker checker;
    return checker.Check(data, len) && checker.IsComplete();
}

//-----------------------------------------------------------------------------
// Applies the mask of a client, or removes it. It is repeated every 4 bytes.
// mask_pos : where the former piece of the same frame has ended, 0 ~ 3
inline void ApplyWebSocketMask(const unsigned char* mask, size_t mask_pos, char* data, size_t len) {
    unsigned char mask_bytes[8];
    for (size_t i = 0; i < sizeof(mask_bytes); i++) {
        mask_bytes[i] = mask[(mask_pos + i) % WEBSOCKET_MASK_LEN];
    }
    uint64_t mask_word = 0;
    memcpy(&mask_word, mask_bytes, sizeof(mask_word));
    size_t pos = 0;
    for (; len - pos >= sizeof(mask_word); pos += sizeof(mask_word)) {
        uint64_t word = 0;
        memcpy(&word, data + pos, sizeof(word));
        word ^= mask_word;
        memcpy(data + pos, &word, sizeof(word));
    }
    for (; pos < len; pos++) {
        data[pos] = static_cast<char>(static_cast<unsigned char>(data[pos]) ^
                                      mask_bytes[pos % sizeof(mask_bytes)]);
    }
}

//-----------------------------------------------------------------------------
// A complete frame. Messages are never sent in several frames.
// mask : WEBSOCKET_MASK_LEN bytes, only for the frames of a client. nullptr : a server
inline std::string BuildWebSocketFrame(ENUM_WEBSOCKET_OPCODE opcode, const char* data, size_t len,
                                       const unsigned char* mask = nullptr) {
    const int mask_bit = mask != nullptr ? 0x80 : 0;
    std::string frame;
    frame.reserve(MAX_WEBSOCKET_HEADER_LEN + WEBSOCKET_MASK_LEN + len);
    frame += static_cast<char>(0x80 | opcode); // 0x80 : the last frame of the message
    size_t len_field_size = 0;
    if (len < 126) {
        frame += static_cast<char>(mask_bit | static_cast<int>(len));
    } else if (len <= 0xFFFF) {
        frame += static_cast<char>(mask_bit | 126);
        len_field_size = 2;
    } else {
        frame += static_cast<char>(mask_bit | 127);
        len_field_size = 8;
    }
    for (size_t i = len_field_size; i > 0; i--) {
        frame += static_cast<char>((static_cast<uint64_t>(len) >> ((i - 1) * 8)) & 0xFF);
    }
    if (mask != nullptr) {
        frame.append(reinterpret_cast<const char*>(mask), WEBSOCKET_MASK_LEN);
    }
    if (len > 0) {
        const size_t header_len = frame.length();
        frame.append(data, len);
        if (mask != nullptr) {
            ApplyWebSocketMask(mask, 0, &frame[header_len], len);
        }
    }
    return frame;
}
// code 0 : without a code and a reason
inline std::string BuildWebSocketCloseFrame(int code, const std::string& reason,
                                            const unsigned char* mask = nullptr) {
    std::string payload;
    if (code != 0) {
        payload += static_cast<char>((code >> 8) & 0xFF);
        payload += static_cast<char>(code & 0xFF);
        payload += reason;
    }
    return BuildWebSocketFrame(WEBSOCKET_CLOSE, payload.data(), payload.length(), mask);
}

//-----------------------------------------------------------------------------
typedef enum _ENUM_WEBSOCKET_EVENT_ {
    WEBSOCKET_EVENT_NEED_MORE = 0 , // everything was used
    WEBSOCKET_EVENT_MESSAGE ,       // see GetMessageData(), IsText()
    WEBSOCKET_EVENT_PING ,          // see GetControlData()
    WEBSOCKET_EVENT_PONG ,
    WEBSOCKET_EVENT_CLOSE ,         // see GetCloseCode()
    WEBSOCKET_EVENT_FAILED          // see GetCloseCode() : the connection must be closed
} ENUM_WEBSOCKET_EVENT ;

// Reads the frames of the peer.
// Everything comes from the network, never trust it.
class WebSocketReader {
public :
    // is_masked : true for the frames of a client, false for the ones of a server
    explicit WebSocketReader(bool is_masked = true) : is_masked_(is_masked) {}

    // Reads until something is complete. used_len : so much of data was used, at least 1 byte.
    // Afterwards, call this again with the rest. What was complete is valid until then.
    ENUM_WEBSOCKET_EVENT Read(const char* data, size_t len, size_t max_message_len,
                              size_t* used_len) {
        size_t pos = 0;
        while (true) {
            if (header_len_ < needed_header_len_) {
                const size_t copy_len = (std::min)(needed_header_len_ - header_len_, len - pos);
                memcpy(header_ + header_len_, data + pos, copy_len);
                header_len_ += copy_len;
                pos += copy_len;
                *used_len = pos;
                if (header_len_ < needed_header_len_) {
                    return WEBSOCKET_EVENT_NEED_MORE;
                }
                if (needed_header_len_ == MIN_HEADER_LEN) {
                    if (!CheckFirstBytes()) {
                        return Fail(WEBSOCKET_CLOSE_PROTOCOL_ERROR);
                    }
                    needed_header_len_ += GetLenFieldSize() + (is_masked_ ? WEBSOCKET_MASK_LEN : 0);
                    if (header_len_ < needed_header_len_) {
                        continue;
                    }
                }
                const int close_code = BeginPayload(max_message_len);
                if (close_code != 0) {
                    return Fail(close_code);
                }
            }
            const size_t payload_len = static_cast<size_t>(
                (std::min<uint64_t>)(rest_payload_len_, len - pos));
            if (payload_len > 0) {
                std::string& payload = IsControlFrame() ? control_ : message_;
                const size_t former_len = payload.length();
                payload.append(data + pos, payload_len);
                if (is_masked_) {
                    Unmask(&payload[former_len], payload_len);
                }
                rest_payload_len_ -= payload_len;
                pos += payload_len;
                *used_len = pos;
                if (!IsControlFrame() && is_text_ &&
                    !utf8_checker_.Check(&payload[former_len], payload_len)) {
                    return Fail(WEBSOCKET_CLOSE_INVALID_TEXT);
                }
            }
            if (rest_payload_len_ > 0) {
                return WEBSOCKET_EVENT_NEED_MORE;
            }
            // The frame is complete.
            header_len_ = 0;
            needed_header_len_ = MIN_HEADER_LEN;
            if (IsControlFrame()) {
                return EndControlFrame();
            }
            if (IsLastFrame()) {
                is_message_open_ = false;
                if (is_text_ && !utf8_checker_.IsComplete()) {
                    return Fail(WEBSOCKET_CLOSE_INVALID_TEXT);
                }
                return WEBSOCKET_EVENT_MESSAGE;
            }
        }
    }
    const std::string& GetMessageData() const { return message_; }
    const std::string& GetControlData() const { return control_; }
    bool IsText() const { return is_text_; }
    // 0 : the peer gave none
    int GetCloseCode() const { return close_code_; }
    // Only for WEBSOCKET_EVENT_CLOSE. Valid UTF-8
    std::string GetCloseReason() const { return control_.length() > 2 ? control_.substr(2) : ""; }

    // The message is not used any more. Keeps not more than max_kept_len bytes of memory.
    void ReleaseMessage(size_t max_kept_len) {
        if (message_.capacity() > max_kept_len) {
            std::string().swap(message_);
        }
        message_.clear();
    }

private :
    static const size_t MIN_HEADER_LEN = 2;

    bool IsLastFrame() const { return (header_[0] & 0x80) != 0; }
    int  GetOpcode() const { return header_[0] & 0x0F; }
    bool IsControlFrame() const { return (header_[0] & 0x08) != 0; }
    int  GetShortLen() const { return header_[1] & 0x7F; }
    size_t GetLenFieldSize() const {
        return GetShortLen() == 127 ? 8 : (GetShortLen() == 126 ? 2 : 0);
    }

    ENUM_WEBSOCKET_EVENT Fail(int close_code) {
        close_code_ = close_code;
        return WEBSOCKET_EVENT_FAILED;
    }

    // Is this frame allowed now? The length is not known yet.
    bool CheckFirstBytes() const {
        if ((header_[0] & 0x70) != 0 || // needs an extension
            ((header_[1] & 0x80) != 0) != is_masked_) { // clients must use a mask, servers must not
            return false;
        }
        switch (GetOpcode()) {
        case WEBSOCKET_CONTINUATION :
            return is_message_open_;
        case WEBSOCKET_TEXT :
        case WEBSOCKET_BINARY :
            return !is_message_open_;
        case WEBSOCKET_CLOSE :
        case WEBSOCKET_PING :
        case WEBSOCKET_PONG :
            return IsLastFrame() &&
                   GetShortLen() <= static_cast<int>(MAX_WEBSOCKET_CONTROL_LEN);
        default :
            return false;
        }
    }

    // The header is complete. returns the code for closing the connection, 0 if it is valid
    int BeginPayload(size_t max_message_len) {
        uint64_t payload_len = static_cast<uint64_t>(GetShortLen());
        const size_t len_field_size = GetLenFieldSize();
        if (len_field_size > 0) {
            payload_len = 0;
            for (size_t i = 0; i < len_field_size; i++) {
                payload_len = (payload_len << 8) | header_[MIN_HEADER_LEN + i];
            }
            // The highest bit must be 0, and the shortest form must be used.
            if ((payload_len >> 63) != 0 ||
                payload_len < (len_field_size == 2 ? 126u : 0x10000u)) {
                return WEBSOCKET_CLOSE_PROTOCOL_ERROR;
            }
        }
        rest_payload_len_ = payload_len;
        mask_pos_ = 0;
        if (IsControlFrame()) {
            control_.clear();
            return 0;
        }
        if (GetOpcode() != WEBSOCKET_CONTINUATION) {
            is_message_open_ = true;
            is_text_ = GetOpcode() == WEBSOCKET_TEXT;
            utf8_checker_ = Utf8Checker();
            message_.clear();
        }
        // No memory is allocated for a length that was only announced.
        if (payload_len > max_message_len || message_.length() > max_message_len - payload_len) {
            return WEBSOCKET_CLOSE_TOO_LARGE;
        }
        return 0;
    }

    ENUM_WEBSOCKET_EVENT EndControlFrame() {
        if (GetOpcode() == WEBSOCKET_PING) {
            return WEBSOCKET_EVENT_PING;
        }
        if (GetOpcode() == WEBSOCKET_PONG) {
            return WEBSOCKET_EVENT_PONG;
        }
        close_code_ = 0;
        if (control_.empty()) {
            return WEBSOCKET_EVENT_CLOSE;
        }
        if (control_.length() == 1) {
            return Fail(WEBSOCKET_CLOSE_PROTOCOL_ERROR);
        }
        const int code = (static_cast<unsigned char>(control_[0]) << 8) |
                          static_cast<unsigned char>(control_[1]);
        if (!IsValidWebSocketCloseCode(code)) {
            return Fail(WEBSOCKET_CLOSE_PROTOCOL_ERROR);
        }
        if (!IsValidUtf8(control_.data() + 2, control_.length() - 2)) {
            return Fail(WEBSOCKET_CLOSE_INVALID_TEXT);
        }
        close_code_ = code;
        return WEBSOCKET_EVENT_CLOSE;
    }

    // The mask goes on where the former piece has ended.
    void Unmask(char* data, size_t len) {
        ApplyWebSocketMask(header_ + needed_header_len_ - WEBSOCKET_MASK_LEN, mask_pos_, data, len);
        mask_pos_ = (mask_pos_ + len) % WEBSOCKET_MASK_LEN;
    }

    bool          is_masked_;
    unsigned char header_[14]; // 2 bytes, 0, 2 or 8 bytes for the length, 4 bytes for the mask
    size_t        header_len_ {0}; // received
    size_t        needed_header_len_ {MIN_HEADER_LEN};
    uint64_t      rest_payload_len_ {0};
    size_t        mask_pos_ {0};
    std::string   control_; // ping, pong and close may arrive between the frames of a message
    std::string   message_;
    bool          is_message_open_ {false}; // more frames of this message follow
    bool          is_text_ {false};
    Utf8Checker   utf8_checker_;
    int           close_code_ {0};
};

inline std::string ToLowerAscii(std::string text) {
    for (char& ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return text;
}
inline std::string TrimBlanks(const std::string& text) {
    const size_t first = text.find_first_not_of(" \t");
    const size_t last  = text.find_last_not_of(" \t");
    return first == std::string::npos ? "" : text.substr(first, last - first + 1);
}
// "a, b" -> "a", "b"
inline std::vector<std::string> SplitHeaderValue(const std::string& value) {
    std::vector<std::string> items;
    size_t pos = 0;
    while (pos <= value.length()) {
        const size_t end = (std::min)(value.find(',', pos), value.length());
        const std::string item = TrimBlanks(value.substr(pos, end - pos));
        if (!item.empty()) {
            items.push_back(item);
        }
        pos = end + 1;
    }
    return items;
}
// The names of headers and subprotocols
inline bool IsHttpToken(const std::string& text) {
    return !text.empty() && text.find_first_not_of("!#$%&'*+-.^_`|~0123456789"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") == std::string::npos;
}

//-----------------------------------------------------------------------------
// The headers of a request or a response, the names in lower case.
typedef std::vector<std::pair<std::string, std::string>> HttpHeaders;

// If there are several ones with this name, the values are separated by ", ".
inline std::string GetHttpHeader(const HttpHeaders& headers, const std::string& name) {
    std::string value;
    const std::string lower_name = ToLowerAscii(name);
    for (const std::pair<std::string, std::string>& header : headers) {
        if (header.first == lower_name) {
            value += (value.empty() ? "" : ", ") + header.second;
        }
    }
    return value;
}
inline bool HasHttpHeaderItem(const HttpHeaders& headers, const std::string& name,
                              const std::string& lower_item) {
    for (const std::string& item : SplitHeaderValue(GetHttpHeader(headers, name))) {
        if (ToLowerAscii(item) == lower_item) {
            return true;
        }
    }
    return false;
}
// \r and \n are allowed only together, at the end of a line.
inline bool HasInvalidHttpCharacter(const std::string& head) {
    for (size_t pos = 0; pos < head.length(); pos++) {
        const unsigned char ch = static_cast<unsigned char>(head[pos]);
        if (ch == '\r' && head.compare(pos, 2, "\r\n") == 0) {
            pos++;
        } else if ((ch < 0x20 && ch != '\t') || ch == 0x7F) {
            return true;
        }
    }
    return false;
}
// head : every line ends with \r\n. pos : the begin of the first header
// returns false if they are invalid
inline bool ParseHttpHeaders(const std::string& head, size_t pos, HttpHeaders* headers) {
    while (pos < head.length()) {
        const size_t end = head.find("\r\n", pos);
        const size_t colon = head.find(':', pos);
        if (colon == std::string::npos || colon > end ||
            !IsHttpToken(head.substr(pos, colon - pos))) {
            return false;
        }
        headers->push_back(std::make_pair(ToLowerAscii(head.substr(pos, colon - pos)),
                                          TrimBlanks(head.substr(colon + 1, end - colon - 1))));
        pos = end + 2;
    }
    return true;
}
/// @endcond

////////////////////////////////////////////////////////////////////////////////
/// The request of a client that wants to connect, see
/// ASockWebSocketServerBase::OnWebSocketRequest().
struct WebSocketRequest {
    /// What follows the address in the url, for example "/chat?room=1". Percent-encoded, as the
    /// client sent it.
    std::string path;
    /// The subprotocol that will be used, empty if there is none.
    /// See ASockWebSocketServerBase::SetWebSocketProtocols().
    std::string protocol;

    /// The value of a header, for example "Origin", "Cookie" or "Authorization".
    /// If the client sent it several times, the values are separated by ", ".
    /// @param name  upper and lower case are the same
    /// @return empty if there is no such header
    std::string GetHeader(const std::string& name) const {
        return GetHttpHeader(headers, name);
    }
    /// @cond INTERNAL
    HttpHeaders headers;

    // head : the request line and the headers, every line ends with \r\n
    // returns the status for refusing it, empty if it is valid
    std::string Parse(const std::string& head) {
        // GET /chat HTTP/1.1
        const size_t line_end = head.find("\r\n");
        const std::string line = head.substr(0, line_end);
        const size_t path_begin = line.find(' ') + 1; // 0 if there is none
        const size_t path_end = line.rfind(' ');
        if (path_begin == 0 || path_end <= path_begin) {
            return "400 Bad Request";
        }
        if (line.compare(0, path_begin, "GET ") != 0) {
            return "405 Method Not Allowed";
        }
        if (line.substr(path_end) != " HTTP/1.1") {
            return "505 HTTP Version Not Supported";
        }
        path = line.substr(path_begin, path_end - path_begin);
        if (path.find(' ') != std::string::npos || HasInvalidHttpCharacter(head) ||
            !ParseHttpHeaders(head, line_end + 2, &headers)) {
            return "400 Bad Request";
        }
        return CheckHeaders();
    }

private :
    std::string CheckHeaders() const {
        if (!HasHttpHeaderItem(headers, "Upgrade", "websocket") ||
            !HasHttpHeaderItem(headers, "Connection", "upgrade") ||
            GetHeader("Sec-WebSocket-Version") != "13") {
            return "426 Upgrade Required";
        }
        if (GetHeader("Host").empty() || !IsValidWebSocketKey(GetHeader("Sec-WebSocket-Key")) ||
            !GetHeader("Content-Length").empty() || !GetHeader("Transfer-Encoding").empty()) {
            return "400 Bad Request";
        }
        return "";
    }
    /// @endcond
};
/// @cond INTERNAL

//-----------------------------------------------------------------------------
// One for each connection, see Context::websocket. Only the thread that handles the received data
// uses it.
struct WebSocketSession {
    // is_server : false for the connection of a client
    explicit WebSocketSession(bool is_server = true) : reader(is_server) {}

    std::string     handshake; // what has arrived of the request, client : of the response
    WebSocketReader reader;
};
/// @endcond

////////////////////////////////////////////////////////////////////////////////
/// What ASockWebSocketServer and ASockTlsWebSocketServer have in common.
/// Clients are usually browsers. The callbacks are the same as for the other servers :
///  - OnClientConnected() is invoked after the handshake of WebSocket is completed, and
///    OnClientDisconnected() only for clients that have completed it.
///  - OnRecvedCompleteData() gets every complete message, see IsTextMessage().
///
/// Send with SendText() or SendBinary(). SendData() and the functions of the raw mode can not be
/// used : they would destroy the format. Files can not be sent.
/// These are done for you : answering pings, joining fragmented messages, checking UTF-8, and the
/// closing handshake. A client that violates the protocol is disconnected.
/// SetMaxPendingSendSize(), SetSendBatching() and SetServerThreadCount() work as usual.
template <typename TcpServer>
class ASockWebSocketServerBase : public TcpServer {
public :
    /// @cond INTERNAL
    ASockWebSocketServerBase() {
        this->is_raw_mode_ = true;
        this->is_websocket_ = true;
        this->max_packet_len_ = MAX_PROTOCOL_DATA_LEN; // see SetMaxPacketLen() of this class
    }
    /// @endcond
    /// Stops the server.
    /// In case of inheritance usage, call StopServer() before your object is destroyed : your
    /// overrides are already gone when this is executed.
    virtual ~ASockWebSocketServerBase() {
        this->StopServer(); // the threads use the members of this class
    }

    //-------------------------------------------------------------------------
    /// Sends a text message to the client whose callback is running.
    /// Use this within the callbacks of the same connection. To send later or from another
    /// thread, keep ctx_ptr->connection_id and use SendTextById().
    /// Does not wait : what the system can not take now is sent later, in the same order.
    /// @param ctx_ptr   the Context that the callback was given
    /// @param data_ptr  your text, it must be UTF-8. It is copied.
    /// @param len       length of your text in bytes
    /// @return false if the connection is closed, if the text is not valid UTF-8 (the browser
    ///         would close the connection), if it is larger than SetMaxPacketLen(), or if too much
    ///         data is waiting (see SetMaxPendingSendSize()).
    ///         true does not mean that the client received it.
    bool SendText(Context* ctx_ptr, const char* data_ptr, size_t len) {
        return SendMessageFrame(ctx_ptr, WEBSOCKET_TEXT, data_ptr, len);
    }
    /// Sends a binary message to the client whose callback is running, see SendText().
    /// It may contain any bytes. A browser gets a Blob or an ArrayBuffer.
    /// @return false in the same cases as SendText()
    bool SendBinary(Context* ctx_ptr, const char* data_ptr, size_t len) {
        return SendMessageFrame(ctx_ptr, WEBSOCKET_BINARY, data_ptr, len);
    }

    //-------------------------------------------------------------------------
    /// Sends a text message to a client, from anywhere.
    /// Can be called by any thread at any time while this object exists.
    /// The message never goes to another client.
    /// @param connection_id  Context::connection_id, read it within a callback
    /// @param data_ptr       your text, it must be UTF-8. It is copied.
    /// @param len            length of your text in bytes
    /// @return false if that connection is closed, and in the same cases as SendText()
    bool SendTextById(uint64_t connection_id, const char* data_ptr, size_t len) {
        return IsValidMessage(WEBSOCKET_TEXT, data_ptr, len) &&
               SendFrameById(connection_id, BuildWebSocketFrame(WEBSOCKET_TEXT, data_ptr, len));
    }
    /// Sends a binary message to a client, from anywhere, see SendTextById().
    /// @return false if that connection is closed, and in the same cases as SendText()
    bool SendBinaryById(uint64_t connection_id, const char* data_ptr, size_t len) {
        return IsValidMessage(WEBSOCKET_BINARY, data_ptr, len) &&
               SendFrameById(connection_id, BuildWebSocketFrame(WEBSOCKET_BINARY, data_ptr, len));
    }

    //-------------------------------------------------------------------------
    /// Sends the same text message to all clients that are connected now.
    /// Can be called by any thread at any time while this object exists.
    /// If too much data is waiting for a client, it does not get this message, the others do. See
    /// SetMaxPendingSendSize() and OnSendReady().
    /// @param data_ptr  your text, it must be UTF-8. It is copied.
    /// @param len       length of your text in bytes
    /// @return For how many clients was it accepted? Always 0 if the text is not valid UTF-8 or
    ///         larger than SetMaxPacketLen().
    size_t SendTextToAll(const char* data_ptr, size_t len) {
        return SendMessageToAll(WEBSOCKET_TEXT, data_ptr, len);
    }
    /// Sends the same binary message to all clients that are connected now, see SendTextToAll().
    /// @return For how many clients was it accepted?
    size_t SendBinaryToAll(const char* data_ptr, size_t len) {
        return SendMessageToAll(WEBSOCKET_BINARY, data_ptr, len);
    }

    //-------------------------------------------------------------------------
    /// Is the message that OnRecvedCompleteData() was given a text?
    /// Call this only within that callback.
    /// @return true : it is valid UTF-8. false : the client sent a binary message.
    bool IsTextMessage(Context* ctx_ptr) const {
        return ctx_ptr->websocket != nullptr && ctx_ptr->websocket->reader.IsText();
    }

    //-------------------------------------------------------------------------
    /// Sends a ping to a client. It answers automatically, then OnRecvedPong() is invoked.
    /// Use it to find out if the client is still there, or to keep a connection alive : many proxies
    /// close it if nothing is sent for about a minute.
    /// Can be called by any thread at any time while this object exists.
    /// @param connection_id  Context::connection_id
    /// @return false if that connection is closed, or if too much data is waiting
    bool SendPingById(uint64_t connection_id) {
        return SendFrameById(connection_id, BuildWebSocketFrame(WEBSOCKET_PING, nullptr, 0));
    }

    //-------------------------------------------------------------------------
    /// Closes the connection of a client after everything was sent that is waiting.
    /// The browser gets the code and the reason in its close event. DisconnectById() closes the
    /// connection at once, then the browser reports an error (code 1006).
    /// Can be called by any thread at any time while this object exists.
    /// Returns without waiting. From now on nothing more can be sent, and no more messages of this
    /// client are given to you. OnClientDisconnected() is invoked when the client has closed the
    /// connection too, or if it does not do that within 10 seconds after everything was given to
    /// the system.
    /// @param connection_id  Context::connection_id
    /// @param code           1000 : normal. 1001 : the server is shut down. 3000 ~ 4999 : your own.
    ///                       See RFC 6455 7.4 for the others.
    /// @param reason         UTF-8, up to 123 bytes
    /// @return false if that connection is already closed, or if the code or the reason is invalid
    bool CloseWebSocketById(uint64_t connection_id, int code = 1000,
                            const std::string& reason = "") {
        if (!IsValidWebSocketCloseCode(code) || reason.length() > MAX_WEBSOCKET_CONTROL_LEN - 2 ||
            !IsValidUtf8(reason.data(), reason.length())) {
            this->err_msg_ = "websocket error [the code or the reason for closing is invalid]";
            return false;
        }
        const std::string frame = BuildWebSocketCloseFrame(code, reason);
        return this->SendLastDataById(connection_id, frame.data(), frame.length());
    }

    //-------------------------------------------------------------------------
    /// Upper limit of the length of one message, for send and receive.
    /// A client that sends a larger one is disconnected.
    /// Call this before running the server.
    /// @param max_packet_len  1 ~ MAX_PROTOCOL_DATA_LEN - 10. Default : DEFAULT_MAX_PACKET_LEN
    /// @return false if max_packet_len is invalid
    bool SetMaxPacketLen(size_t max_packet_len) {
        if (max_packet_len == 0 ||
            max_packet_len > MAX_PROTOCOL_DATA_LEN - MAX_WEBSOCKET_HEADER_LEN) {
            this->err_msg_ = "max packet length is invalid";
            return false;
        }
        max_message_len_ = max_packet_len;
        return true;
    }

    //-------------------------------------------------------------------------
    /// The subprotocols that you support, for example {"mqtt"}. None by default.
    /// A client may offer several ones : the first one that is in this list is used, see
    /// WebSocketRequest::protocol. A browser closes the connection if none of them is.
    /// Call this before running the server.
    /// @return false if a name is invalid
    bool SetWebSocketProtocols(std::vector<std::string> protocols) {
        for (const std::string& protocol : protocols) {
            if (!IsHttpToken(protocol)) {
                this->err_msg_ = "websocket error [the name of a protocol is invalid]";
                return false;
            }
        }
        protocols_ = std::move(protocols);
        return true;
    }

    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for the requests of clients.
    /// It is invoked instead of OnWebSocketRequest(), see there for the details.
    /// Call this before running the server.
    /// @return false if cb is null
    bool SetCbOnWebSocketRequest(std::function<bool(Context*, const WebSocketRequest&)> cb) {
        if (cb == nullptr) {
            this->err_msg_ = "callback is null";
            return false;
        }
        cb_on_websocket_request_ = cb;
        return true;
    }
    /// Composition usage : sets the callback for pongs.
    /// It is invoked instead of OnRecvedPong(), see there for the details.
    /// Call this before running the server.
    /// @return false if cb is null
    bool SetCbOnRecvedPong(std::function<void(Context*)> cb) {
        if (cb == nullptr) {
            this->err_msg_ = "callback is null";
            return false;
        }
        cb_on_recved_pong_ = cb;
        return true;
    }

private :
    /// Inheritance usage : override this to decide who may connect.
    /// Invoked once for each client, before OnClientConnected(). You can not send yet, and
    /// Context::connection_id is not set. But you can already set Context::user_data, for example
    /// to the name of the user.
    /// Every web page can try to connect to your server from the browser of its visitors, and the
    /// browser sends the cookies of your site with it. So if you use cookies, or if the server is
    /// reachable only from inside of a network, check that request.GetHeader("Origin") is your
    /// own page.
    /// Do not wait here : other clients of the same thread are not handled meanwhile.
    /// @return true : accept it. false : refuse it with "403 Forbidden".
    virtual bool OnWebSocketRequest(Context* /*ctx_ptr*/, const WebSocketRequest& /*request*/) {
        return true;
    }
    /// Inheritance usage : override this to be notified when a client has answered a ping, see
    /// SendPingById().
    virtual void OnRecvedPong(Context* /*ctx_ptr*/) {}

    /// @cond INTERNAL
    // These would destroy the format.
    using TcpServer::SendData;                // use SendText(), SendBinary()
    using TcpServer::SendDataById;            // use SendTextById(), SendBinaryById()
    using TcpServer::SendFileById;
    using TcpServer::DisconnectAfterSendById; // use CloseWebSocketById()
    using TcpServer::SetRawMode;
    using TcpServer::SetPacketDelimiter;
    using TcpServer::SetPacketLengthField;
    using TcpServer::SetCbOnRecvedRawData;

    size_t                   max_message_len_ {DEFAULT_MAX_PACKET_LEN}; // see SetMaxPacketLen()
    std::vector<std::string> protocols_; // see SetWebSocketProtocols()
    // nullptr : OnWebSocketRequest(), OnRecvedPong() are invoked instead.
    std::function<bool(Context*, const WebSocketRequest&)> cb_on_websocket_request_ {nullptr};
    std::function<void(Context*)> cb_on_recved_pong_ {nullptr};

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
    bool SendMessageFrame(Context* ctx_ptr, ENUM_WEBSOCKET_OPCODE opcode,
                          const char* data_ptr, size_t len) {
        if (ctx_ptr->is_ws_handshaking) {
            this->err_msg_ = "send error [not connected]";
            return false;
        }
        if (!IsValidMessage(opcode, data_ptr, len)) {
            return false;
        }
        const std::string frame = BuildWebSocketFrame(opcode, data_ptr, len);
        return this->SendData(ctx_ptr, frame.data(), frame.length());
    }
    bool SendFrameById(uint64_t connection_id, const std::string& frame) {
        return this->SendDataById(connection_id, frame.data(), frame.length());
    }
    size_t SendMessageToAll(ENUM_WEBSOCKET_OPCODE opcode, const char* data_ptr, size_t len) {
        if (!IsValidMessage(opcode, data_ptr, len)) {
            return 0;
        }
        const std::string frame = BuildWebSocketFrame(opcode, data_ptr, len);
        return this->SendDataToAll(frame.data(), frame.length());
    }

    //-------------------------------------------------------------------------
    // Everything is used at once : the session keeps what is not complete.
    size_t OnRecvedRawData(Context* ctx_ptr, const char* const data_ptr, size_t len) final {
        if (ctx_ptr->websocket == nullptr) {
            ctx_ptr->websocket = std::make_shared<WebSocketSession>();
        }
        if (ctx_ptr->is_ws_handshaking) {
            return HandleRequest(ctx_ptr, data_ptr, len);
        }
        WebSocketReader& reader = ctx_ptr->websocket->reader;
        size_t pos = 0;
        while (pos < len) {
            size_t used_len = 0;
            const ENUM_WEBSOCKET_EVENT event =
                reader.Read(data_ptr + pos, len - pos, max_message_len_, &used_len);
            pos += used_len;
            if (event == WEBSOCKET_EVENT_NEED_MORE) {
                break;
            }
            HandleEvent(ctx_ptr, event);
            if (ctx_ptr->is_disconnect_requested || ctx_ptr->is_disconnect_after_send ||
                !ctx_ptr->is_connected) {
                break; // the rest is not used
            }
        }
        return len;
    }
    void HandleEvent(Context* ctx_ptr, ENUM_WEBSOCKET_EVENT event) {
        WebSocketReader& reader = ctx_ptr->websocket->reader;
        switch (event) {
        case WEBSOCKET_EVENT_MESSAGE :
            this->GiveCompleteData(ctx_ptr, reader.GetMessageData().data(),
                                   reader.GetMessageData().length());
            // do not keep the memory of a big message
            reader.ReleaseMessage(this->max_data_len_);
            break;
        case WEBSOCKET_EVENT_PING : {
            // If too much data is waiting, it is dropped : the client sees that data arrives.
            const std::string frame = BuildWebSocketFrame(WEBSOCKET_PONG,
                                                          reader.GetControlData().data(),
                                                          reader.GetControlData().length());
            this->SendData(ctx_ptr, frame.data(), frame.length());
            break;
        }
        case WEBSOCKET_EVENT_PONG :
            if (cb_on_recved_pong_ != nullptr) {
                cb_on_recved_pong_(ctx_ptr);
            } else {
                OnRecvedPong(ctx_ptr);
            }
            break;
        default : { // WEBSOCKET_EVENT_CLOSE : the answer has the same code
            if (event == WEBSOCKET_EVENT_FAILED) {
                this->ReportWarning(ASOCK_WHERE, "websocket error [closed with code " +
                                    std::to_string(reader.GetCloseCode()) + "]", ctx_ptr);
            }
            const std::string frame = BuildWebSocketCloseFrame(reader.GetCloseCode(), "");
            this->SendLastData(ctx_ptr, frame.data(), frame.length());
            break;
        }
        }
    }

    //-------------------------------------------------------------------------
    // The handshake. returns how much was used : frames may follow the request.
    size_t HandleRequest(Context* ctx_ptr, const char* data_ptr, size_t len) {
        std::string& received = ctx_ptr->websocket->handshake;
        const size_t former_len = received.length();
        received.append(data_ptr, (std::min)(len, MAX_WEBSOCKET_REQUEST_LEN - former_len));
        const size_t head_end = received.find("\r\n\r\n", former_len < 3 ? 0 : former_len - 3);
        if (head_end == std::string::npos) {
            if (received.length() == MAX_WEBSOCKET_REQUEST_LEN) {
                RefuseInvalidRequest(ctx_ptr, "431 Request Header Fields Too Large");
            }
            return len;
        }
        WebSocketRequest request;
        const std::string refuse_status = request.Parse(received.substr(0, head_end + 2));
        std::string().swap(received); // not necessary any more
        if (!refuse_status.empty()) {
            RefuseInvalidRequest(ctx_ptr, refuse_status);
            return len;
        }
        request.protocol = ChooseProtocol(request);
        const bool is_accepted = cb_on_websocket_request_ != nullptr ?
                                 cb_on_websocket_request_(ctx_ptr, request) :
                                 OnWebSocketRequest(ctx_ptr, request);
        if (!is_accepted) {
            RefuseRequest(ctx_ptr, "403 Forbidden");
            return len;
        }
        const std::string answer = "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " +
            GetWebSocketAcceptKey(request.GetHeader("Sec-WebSocket-Key")) + "\r\n" +
            (request.protocol.empty() ? "" :
             "Sec-WebSocket-Protocol: " + request.protocol + "\r\n") + "\r\n";
        if (this->SendData(ctx_ptr, answer.data(), answer.length())) {
            this->CompleteWebSocketHandshake(ctx_ptr);
        }
        return head_end + 4 - former_len;
    }
    // Not if the user has refused it : that is not an error.
    void RefuseInvalidRequest(Context* ctx_ptr, const std::string& status) {
        this->ReportWarning(ASOCK_WHERE, "websocket handshake error [" + status + "]", ctx_ptr);
        RefuseRequest(ctx_ptr, status);
    }
    void RefuseRequest(Context* ctx_ptr, const std::string& status) {
        const std::string body = status + "\nThis is a WebSocket server.\n";
        const std::string answer = "HTTP/1.1 " + status + "\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade, close\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "Content-Type: text/plain\r\n"
            "Content-Length: " + std::to_string(body.length()) + "\r\n\r\n" + body;
        this->SendLastData(ctx_ptr, answer.data(), answer.length());
    }
    std::string ChooseProtocol(const WebSocketRequest& request) const {
        for (const std::string& offered :
             SplitHeaderValue(request.GetHeader("Sec-WebSocket-Protocol"))) {
            if (std::find(protocols_.begin(), protocols_.end(), offered) != protocols_.end()) {
                return offered;
            }
        }
        return "";
    }
    /// @endcond
};
} //namespace
#endif
