/******************************************************************************
MIT License

Copyright (c) 2025 jung hyun, ko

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

#ifndef ASOCKCOMM_HPP
#define ASOCKCOMM_HPP

#include <chrono>
#include <cstdint>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

//-----------------------------------------------------------------------------
#if defined __APPLE__ || defined __linux__
#include <atomic>
#include <iostream>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/un.h>

#ifdef __APPLE__
#include <sys/select.h>
#include <sys/types.h>
#include <sys/event.h>
#endif

#if __linux__
#include <sys/epoll.h>
#include <sched.h>
#endif

#endif //__APPLE__ , __linux__

//-----------------------------------------------------------------------------
// WIN32 is defined by cmake, the compiler itself defines _WIN32 only.
#if defined(_WIN32) && !defined(WIN32)
#define WIN32 1
#endif

#ifdef WIN32
#pragma comment(lib, "Ws2_32.lib")
#include <atomic>
#include <iostream>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <afunix.h> 
#endif //WIN32

//-----------------------------------------------------------------------------
#include "asock_buffer.hpp"

namespace asock {
/// @cond INTERNAL
typedef struct  sockaddr_in SOCKADDR_IN ;
typedef struct  sockaddr_in6 SOCKADDR_IN6 ;
typedef struct  sockaddr    SOCKADDR ;
// The address of a TCP or UDP socket. v4.sin_family tells which one is used, also for v6.
typedef union _SOCKET_ADDRESS_ {
    SOCKADDR_IN  v4;
    SOCKADDR_IN6 v6;
    socklen_t GetLen() const {
        return v4.sin_family == AF_INET6 ? sizeof(v6) : sizeof(v4);
    }
} SocketAddress ;
/// @endcond
/// See the max_event argument of the servers.
const size_t  DEFAULT_MAX_EVENT =100;
/// See PacketLengthField::uncounted_len.
const size_t  ALL_UP_TO_LENGTH_FIELD = static_cast<size_t>(-1);
/// Where the packets of a protocol contain their length, see SetPacketLengthField().
typedef struct _PACKET_LENGTH_FIELD_ {
    /// How many bytes of the packet are in front of the length field.
    size_t offset {0};
    /// The size of the length field, 1 ~ 4 bytes.
    size_t size {4};
    /// true : the least significant byte is the first one.
    bool   is_little_endian {false};
    /// How many bytes of the packet are not counted by the length.
    /// The default is offset + size : the length counts everything behind the length field.
    /// 0 : it counts the whole packet.
    size_t uncounted_len {ALL_UP_TO_LENGTH_FIELD};
} PacketLengthField;
/// @cond INTERNAL
// OnCalculateDataLen() returns this if the header has not arrived completely yet.
const size_t  MORE_TO_COME        =0;

// What kind of server or client an object is. SetUsage() of the public classes sets it.
typedef enum _ENUM_SOCK_USAGE_ {
    SOCK_USAGE_UNKNOWN = 0 ,
    SOCK_USAGE_TCP_SERVER ,
    SOCK_USAGE_UDP_SERVER ,
    SOCK_USAGE_IPC_SERVER , 
    SOCK_USAGE_TCP_CLIENT ,
    SOCK_USAGE_UDP_CLIENT ,
    SOCK_USAGE_IPC_CLIENT 
} ENUM_SOCK_USAGE ;

// Every packet starts with the length of the user data : 4 bytes, unsigned, most
// significant byte first (network byte order).
// It is read and written byte by byte : this does not depend on the byte order, the
// alignment and the struct padding of the platform.
typedef struct _ST_HEADER_ {
    char data_len[4];
} ST_HEADER ;
const size_t ASOCK_HEADER_SIZE = sizeof(ST_HEADER);
static_assert(ASOCK_HEADER_SIZE == 4, "the header is sent as it is : no padding is allowed");

// len must not exceed MAX_PROTOCOL_DATA_LEN.
inline void BuildHeader(ST_HEADER* header, size_t len) {
    const uint32_t value = static_cast<uint32_t>(len);
    header->data_len[0] = static_cast<char>((value >> 24) & 0xFF);
    header->data_len[1] = static_cast<char>((value >> 16) & 0xFF);
    header->data_len[2] = static_cast<char>((value >> 8) & 0xFF);
    header->data_len[3] = static_cast<char>(value & 0xFF);
}

// returns the length of the user data.
// It comes from the network, never trust it : the caller must check the limit.
inline size_t ParseHeader(const char* header) {
    // char may be signed
    const unsigned char* bytes = reinterpret_cast<const unsigned char*>(header);
    return (static_cast<uint32_t>(bytes[0]) << 24) |
           (static_cast<uint32_t>(bytes[1]) << 16) |
           (static_cast<uint32_t>(bytes[2]) << 8) |
            static_cast<uint32_t>(bytes[3]);
}

/// @endcond
/// The default of the max_data_len arguments : 1400 bytes of your data and the header.
const size_t  DEFAULT_BUFFER_SIZE = ASOCK_HEADER_SIZE + 1400 ;

/// The number of cpu cores that this process may use, see SetServerThreadCount().
inline size_t GetCpuCoreCount() {
#if defined __linux__ && defined CPU_COUNT
    // Only the cores that this process may use (taskset, docker --cpuset-cpus)
    cpu_set_t usable_cores;
    if (sched_getaffinity(0, sizeof(usable_cores), &usable_cores) == 0) {
        return CPU_COUNT(&usable_cores);
    }
#endif
    const size_t core_cnt = std::thread::hardware_concurrency();
    return core_cnt > 0 ? core_cnt : 1; // 0 : unknown
}

/// @cond INTERNAL
// Data that the socket could not take, it is sent later. Used on linux and macOS, and by the
// client on windows. The windows server uses PER_IO_DATA instead.
typedef struct _PENDING_SENT_ {
    char*       pending_sent_data ; // new[]. With the header, for TLS encrypted
    size_t      pending_sent_len  ; // what is still to be sent
    SocketAddress udp_remote_addr ; //for udp pending sent
} PENDING_SENT ;

/// @endcond
/// See SetSendBatching(). Collected packets are sent when they exceed this size.
const size_t MAX_SEND_BATCH_LEN = 64 * 1024;
/// @cond INTERNAL

// A thread handles the received data of one connection at a time,
// so one buffer per thread is enough.
inline std::vector<char>& GetSendBatchBuffer() {
    static thread_local std::vector<char> buffer;
    return buffer;
}

//-----------------------------------------------------------------------------
enum class EnumTlsResult {
    TLS_OK,        // done. Decrypt() : there may be more
    TLS_NEED_MORE, // more data of the peer is necessary
    TLS_CLOSED,    // the peer closed the connection properly
    TLS_FAILED     // the connection is not usable any more, see GetErrMsg()
};

// Encrypts and decrypts the data of one connection.
// It never uses the socket : asock receives and sends the encrypted data.
// After every call, there may be data for the peer, see TakeEncrypted().
// Not thread safe : ctx_lock must be held.
class TlsSession {
public :
    virtual ~TlsSession() {}
    // TLS_OK : the handshake is completed (and the certificate of the server is valid).
    virtual EnumTlsResult Handshake() = 0;
    // Hands over data that was received from the socket.
    // It is only stored : call Handshake() or Decrypt() afterwards.
    // Returns false if it failed, see GetErrMsg().
    virtual bool PutEncrypted(const char* data, size_t len) = 0;
    // Call this until it does not return TLS_OK : nobody reports the rest.
    // decrypted_len : the number of bytes written to buffer, 0 if the result is not TLS_OK.
    virtual EnumTlsResult Decrypt(char* buffer, size_t buffer_len, size_t* decrypted_len) = 0;
    // Returns false if it failed : the connection is not usable any more.
    virtual bool Encrypt(const char* data, size_t len) = 0;
    // Appends the data that must be sent to the peer, in this order.
    virtual bool TakeEncrypted(std::vector<char>* encrypted) = 0;
    // Tells the peer that no more data follows.
    virtual void Close() = 0;
    // The reason of the last failure.
    virtual std::string GetErrMsg() const = 0;
};

// Encrypted data is received in pieces of this size (at most).
const size_t TLS_RECV_LEN = 16 * 1024;

struct ErrorInfo; // see asock_error.hpp
struct FileTransfer; // see asock_file.hpp
struct WebSocketSession; // see asock_websocket.hpp

//-----------------------------------------------------------------------------
#if defined __APPLE__ || defined __linux__ 
typedef struct  sockaddr_un SOCKADDR_UN ;
typedef         socklen_t   SOCKLEN_T ;
typedef int SOCKET_T;
/// @endcond
/// One connection, given to the callbacks of a server or client.
/// Only the members described here are for you, the rest is used by asock. Do not change them.
/// Do not store the pointer : after the connection is closed, it is used for a new client.
/// Store connection_id instead.
typedef struct _Context_ {
    /// The socket of this connection. Do not close it.
    SOCKET_T        socket  {-1};
    /// @cond INTERNAL
#ifdef __linux__
    int             ep_fd   {-1}; // server only : epoll of the thread that handles this
#else
    int             kq_fd   {-1}; // server only : kqueue of the thread that handles this
#endif
    // The receive buffer. The same function exists on windows.
    CumBuffer* GetBuffer() {
        return & recv_buffer;
    }
    // Only the thread that handles this connection uses it : no lock is necessary.
    CumBuffer       recv_buffer;
    // Protects the socket, tls and everything that is necessary for sending.
    // It is never held while a callback is running : callbacks may send.
    std::mutex      ctx_lock ; 
    bool            is_packet_len_calculated {false}; // complete_packet_len is valid
    size_t          complete_packet_len {0} ; // of the packet being received, with the header
    // SetPacketDelimiter() : how much of the received data was searched already.
    size_t          searched_len {0};
    std::deque<PENDING_SENT> pending_send_deque ; // oldest first
    bool            is_sent_pending {false}; // new data must wait too : keep the order
    std::atomic<bool> is_connected {false}; // read by user threads
    /// @endcond
    union {
        /// UDP server only : the address of the peer that sent this packet, if the server uses an
        /// IPv4 address. ASockServerBase::GetClientAddress() is easier, and works for TCP too.
        SOCKADDR_IN   udp_remote_addr;
        /// The same if the server uses an IPv6 address, for example "::".
        SOCKADDR_IN6  udp_remote_addr6;
        /// @cond INTERNAL
        SocketAddress client_addr {}; // server only : for TCP too
        /// @endcond
    };
    /// @cond INTERNAL
    // not null while the received data is being handled with SetSendBatching(true)
    std::vector<char>* send_batch {nullptr};
    std::thread::id    send_batch_thread_id;
    // Memory used by the data that waits to be sent, see SetMaxPendingSendSize().
    std::atomic<size_t> pending_send_size {0};
    // A packet was refused, and OnSendReady() was not invoked for it yet. It is invoked when
    // not more than send_ready_size is waiting. Both need ctx_lock.
    bool   is_send_refused {false};
    size_t send_ready_size {0};
    // See DisconnectById(). The server thread closes the connection as soon as it can.
    std::atomic<bool> is_disconnect_requested {false};
    // See DisconnectAfterSendById(). No more data is given to the user or accepted from the user.
    std::atomic<bool> is_disconnect_after_send {false};
    bool is_write_closed {false}; // everything was sent, the peer knows it. Needs ctx_lock.
    /// @endcond
    /// Set for each client connection of a TCP, IPC server. It is never used again, not
    /// even by another server of this process. 0 : no connection. See SendDataById().
    uint64_t        connection_id {0};
    /// For you : anything that belongs to this connection, for example the state of your parser.
    /// ctx_ptr->user_data = std::make_shared<State>();
    /// State* state = static_cast<State*>(ctx_ptr->user_data.get());
    /// Use it only within the callbacks of this connection, then no lock is necessary.
    /// The server releases it after the disconnected callback, the client in Disconnect() or when
    /// it connects again. Not for UDP servers : all peers share one Context.
    std::shared_ptr<void> user_data;
    /// @cond INTERNAL
    std::unique_ptr<TlsSession> tls; // nullptr : the data is not encrypted
    // Server only : the user does not know this connection until the handshake is completed.
    bool is_tls_handshaking {false};
    bool is_ws_handshaking {false}; // WebSocket only, it follows the handshake of TLS
    bool IsHandshaking() const {
        return is_tls_handshaking || is_ws_handshaking;
    }
    // WebSocket server only. nullptr : nothing was received yet
    std::shared_ptr<WebSocketSession> websocket;
    std::chrono::steady_clock::time_point tls_deadline; // see TlsHandshakeTable
    // nullptr : no file was sent or received yet. Needs ctx_lock.
    std::shared_ptr<FileTransfer> files;
    // nullptr : there is no error. See ASockErrorBase::SetCloseReason().
    std::shared_ptr<ErrorInfo> close_reason;
    /// @endcond
} Context ;
/// @cond INTERNAL
#endif //__APPLE__ , __linux__

//-----------------------------------------------------------------------------
#ifdef WIN32
typedef int SOCKLEN_T ;
typedef     SOCKET SOCKET_T;

// What an overlapped operation does.
enum class EnumIOType {
    IO_ACCEPT, // not used
    IO_SEND,
    IO_RECV,
    IO_QUIT, // not used
    IO_FILE, // posted by the server itself : send the next pieces of a file
    IO_UNKNOWN // no operation is running
};

// One overlapped operation of a server. It must stay in memory until the operation completes.
// Every Context has one for receiving, every overlapped send uses one of its own.
// The client only uses the members for receiving, without overlapped operations.
typedef struct _PER_IO_DATA_ {
    OVERLAPPED  overlapped ; // must be the first member, see WorkerThreadRoutine()
    WSABUF      wsabuf; // what the system reads or writes
    EnumIOType  io_type;
    char*       send_buffer {NULL}; // allocated address. wsabuf.buf moves if partially sent
    CumBuffer   cum_buffer; // recv : the receive buffer. send : not used
    size_t      total_send_len {0} ; // send : the length of the data to send
    size_t      complete_recv_len {0} ; // recv : of the packet being received, with the header
    // send : how much of total_send_len was already sent
    size_t      sent_len {0} ; //XXX
    bool        is_packet_len_calculated {false}; // recv : complete_recv_len is valid
} PER_IO_DATA; //XXX 1200 bytes.... 

/// @endcond
/// One connection, given to the callbacks of a server or client.
/// Only the members described here are for you, the rest is used by asock. Do not change them.
/// Do not store the pointer : after the connection is closed, it is used for a new client.
/// Store connection_id instead.
typedef struct _Context_ {
    /// The socket of this connection. Do not close it.
    SOCKET_T  socket{INVALID_SOCKET};
    /// @cond INTERNAL
    SOCKET_T  sock_id_copy{INVALID_SOCKET}; // for log messages : socket is reset when it is closed
    PER_IO_DATA* per_recv_io_ctx { NULL }; // for receiving, with the receive buffer
    // Protects the socket, tls and everything that is necessary for sending.
    // It is never held while a callback is running : callbacks may send.
    std::mutex   ctx_lock ; 
    // Server only : held while a callback of this connection is running, see LockCallback().
    std::mutex   callback_lock ;
    // Server only : outstanding operations. The Context must not be used for another client
    // until both are 0, see ReleaseCtx().
    std::atomic<int>  recv_ref_cnt{ 0 }; 
    std::atomic<int>  send_ref_cnt{ 0 }; 
    // The receive buffer. Only the thread that handles the received data uses it.
    CumBuffer* GetBuffer() {
        return & (per_recv_io_ctx->cum_buffer);
    }
    // SetPacketDelimiter() : how much of the received data was searched already.
    size_t       searched_len {0};
    std::atomic<bool> is_connected {false}; // read by user threads
    /// @endcond
    union {
        /// UDP server only : the address of the peer that sent this packet, if the server uses an
        /// IPv4 address. ASockServerBase::GetClientAddress() is easier, and works for TCP too.
        SOCKADDR_IN   udp_remote_addr;
        /// The same if the server uses an IPv6 address, for example "::".
        SOCKADDR_IN6  udp_remote_addr6;
        /// @cond INTERNAL
        SocketAddress client_addr {}; // server only : for TCP too
        /// @endcond
    };
    /// @cond INTERNAL
    SOCKLEN_T    udp_remote_addr_len {sizeof(SocketAddress)}; //must be valid until WSARecvFrom completes
    std::deque<PENDING_SENT> pending_send_deque ; // client only : oldest first
    bool         is_sent_pending {false}; // client only : new data must wait too, keep the order
    // not null while the received data is being handled with SetSendBatching(true)
    std::vector<char>* send_batch {nullptr};
    std::thread::id    send_batch_thread_id;
    // Memory used by the data that waits to be sent, see SetMaxPendingSendSize().
    std::atomic<size_t> pending_send_size {0};
    // A packet was refused, and OnSendReady() was not invoked for it yet. It is invoked when
    // not more than send_ready_size is waiting. Both need ctx_lock.
    bool   is_send_refused {false};
    size_t send_ready_size {0};
    // See DisconnectById(). The server thread closes the connection as soon as it can.
    std::atomic<bool> is_disconnect_requested {false};
    // See DisconnectAfterSendById(). No more data is given to the user or accepted from the user.
    std::atomic<bool> is_disconnect_after_send {false};
    bool is_write_closed {false}; // everything was sent, the peer knows it. Needs ctx_lock.
    /// @endcond
    /// Set for each client connection of a TCP, IPC server. It is never used again, not
    /// even by another server of this process. 0 : no connection. See SendDataById().
    uint64_t     connection_id {0};
    /// For you : anything that belongs to this connection, for example the state of your parser.
    /// ctx_ptr->user_data = std::make_shared<State>();
    /// State* state = static_cast<State*>(ctx_ptr->user_data.get());
    /// Use it only within the callbacks of this connection, then no lock is necessary.
    /// The server releases it after the disconnected callback, the client in Disconnect() or when
    /// it connects again. Not for UDP servers : all peers share one Context.
    std::shared_ptr<void> user_data;
    /// @cond INTERNAL
    std::unique_ptr<TlsSession> tls; // nullptr : the data is not encrypted
    // Server only : the user does not know this connection until the handshake is completed.
    bool is_tls_handshaking {false};
    bool is_ws_handshaking {false}; // WebSocket only, it follows the handshake of TLS
    bool IsHandshaking() const {
        return is_tls_handshaking || is_ws_handshaking;
    }
    // WebSocket server only. nullptr : nothing was received yet
    std::shared_ptr<WebSocketSession> websocket;
    std::chrono::steady_clock::time_point tls_deadline; // see TlsHandshakeTable
    // nullptr : no file was sent or received yet. Needs ctx_lock.
    std::shared_ptr<FileTransfer> files;
    // nullptr : there is no error. See ASockErrorBase::SetCloseReason().
    std::shared_ptr<ErrorInfo> close_reason;
    std::vector<char> tls_recv_buffer; //must be valid until WSARecv completes
    /// @endcond
} Context ;
/// @cond INTERNAL

#endif //WIN32
/// @endcond

//-----------------------------------------------------------------------------
/// The default of SetMaxPendingSendSize().
const size_t DEFAULT_MAX_PENDING_SEND_SIZE = 64 * 1024 * 1024;
/// @cond INTERNAL
// Every waiting packet needs this much memory in addition to its data (about).
// Without counting it, many tiny packets would use far more memory than the limit.
#ifdef WIN32
const size_t PENDING_SEND_ITEM_SIZE = sizeof(PER_IO_DATA) + 32;
#else
const size_t PENDING_SEND_ITEM_SIZE = sizeof(PENDING_SENT) + 32;
#endif

//-----------------------------------------------------------------------------
// How the end of a packet is found in the raw mode, see SetPacketDelimiter() and
// SetPacketLengthField(). Only one of them is used.
struct PacketFormat {
    std::string       delimiter; // empty : not used
    bool              is_len_field_used {false};
    PacketLengthField len_field; // uncounted_len must be set

    bool IsSet() const {
        return !delimiter.empty() || is_len_field_used;
    }
    // data : everything that is not used yet, it begins with a packet
    // searched_len : so much of data was searched for the delimiter already. 0 for a new packet
    // packet_len : the length of this packet, with the delimiter. MORE_TO_COME if it is not
    //              complete
    // returns false if this is not a valid packet, or if it is larger than max_packet_len
    bool GetPacketLen(const char* data, size_t len, size_t max_packet_len,
                      size_t* searched_len, size_t* packet_len) const {
        *packet_len = MORE_TO_COME;
        if (!delimiter.empty()) {
            size_t pos = *searched_len;
            while (pos + delimiter.length() <= len) {
                // the delimiter can not begin behind this
                const size_t rest_len = len - pos - (delimiter.length() - 1);
                const void* found = memchr(data + pos, delimiter[0], rest_len);
                if (found == nullptr) {
                    pos += rest_len;
                    break;
                }
                pos = static_cast<const char*>(found) - data;
                if (memcmp(data + pos, delimiter.data(), delimiter.length()) == 0) {
                    *searched_len = 0;
                    *packet_len = pos + delimiter.length();
                    return *packet_len <= max_packet_len;
                }
                pos++;
            }
            *searched_len = pos;
            return true;
        }
        const size_t len_field_end = len_field.offset + len_field.size;
        if (len < len_field_end) {
            return true;
        }
        uint64_t total_len = 0;
        for (size_t i = 0; i < len_field.size; i++) {
            // char may be signed
            const unsigned char byte = static_cast<unsigned char>(
                data[len_field.is_little_endian ? len_field_end - 1 - i : len_field.offset + i]);
            total_len = (total_len << 8) | byte;
        }
        // It comes from the network, never trust it.
        total_len += len_field.uncounted_len;
        if (total_len < len_field_end || total_len > max_packet_len) {
            return false;
        }
        if (total_len <= len) {
            *packet_len = static_cast<size_t>(total_len);
        }
        return true;
    }
};

//-----------------------------------------------------------------------------
// Several threads may print errors at the same time. One complete message at a time,
// otherwise the parts of the messages are mixed.
inline void PrintErrMsg(const std::string& msg) {
    static std::mutex print_lock;
    std::lock_guard<std::mutex> lock(print_lock);
    std::cerr << msg;
}

//-----------------------------------------------------------------------------
// Warns if a server calls SendData(Context*) outside of the callbacks of that
// connection : the Context may already belong to another client.
// On in debug builds only. To choose it yourself, define this as 0 or 1 for the whole
// program before including asock.
#ifndef ASOCK_CHECK_SENDDATA
#ifdef NDEBUG
#define ASOCK_CHECK_SENDDATA 0
#else
#define ASOCK_CHECK_SENDDATA 1
#endif
#endif

#if ASOCK_CHECK_SENDDATA
// The connection whose callback is running in this thread.
class CallbackScope {
public :
    // A callback may be invoked within another one, for example by another asock object :
    // the former connection is restored at the end.
    explicit CallbackScope(const Context* ctx_ptr) : former_(Current()) {
        Current() = ctx_ptr;
    }
    ~CallbackScope() {
        Current() = former_;
    }
    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;
    // nullptr : no callback is running in this thread.
    static const Context*& Current() {
        static thread_local const Context* current = nullptr;
        return current;
    }
private :
    const Context* former_;
};

const char* const SEND_DATA_WARNING =
    "SendData() was called outside of the callbacks of this connection. The data may go to "
    "another client if the connection is closed. Keep Context::connection_id and use "
    "SendDataById() instead. (reported once per server)";

// Once per server object, otherwise every packet would be reported.
class SendDataChecker {
public :
    // returns true if the user must be warned : ctx_ptr is not the connection whose callback is
    // running.
    bool IsWarningNecessary(const Context* ctx_ptr) {
        return CallbackScope::Current() != ctx_ptr && !is_warned_.exchange(true);
    }
private :
    std::atomic<bool> is_warned_{false};
};
#else
// The check is off : these do nothing.
class CallbackScope {
public :
    explicit CallbackScope(const Context*) {}
};
const char* const SEND_DATA_WARNING = "";
class SendDataChecker {
public :
    bool IsWarningNecessary(const Context*) { return false; }
};
#endif

//-----------------------------------------------------------------------------
// Finds the Context of a living connection by its id.
// A Context is used again for a new client, so its address does not identify a
// connection. The id does.
class ConnectionTable {
public :
    // The Context must be ready for sending.
    // Gives the connection a new id. It can be found from now on.
    void Add(Context* ctx_ptr) {
        static std::atomic<uint64_t> last_id{0}; // shared by all servers
        std::lock_guard<std::mutex> lock(table_lock_);
        ctx_ptr->connection_id = ++last_id;
        table_[ctx_ptr->connection_id] = ctx_ptr;
    }
    // Every connection that exists now.
    std::vector<uint64_t> GetIds() {
        std::lock_guard<std::mutex> lock(table_lock_);
        std::vector<uint64_t> ids;
        ids.reserve(table_.size());
        for (const auto& item : table_) {
            ids.push_back(item.first);
        }
        return ids;
    }
    // Afterwards nobody finds this Context any more, but a thread that found it before
    // may still hold its ctx_lock : lock it once before the Context is reused or deleted.
    void Remove(Context* ctx_ptr) {
        std::lock_guard<std::mutex> lock(table_lock_);
        table_.erase(ctx_ptr->connection_id);
        ctx_ptr->connection_id = 0;
    }
    // Returns nullptr if the connection does not exist any more.
    // Otherwise ctx_guard holds ctx_lock : this is still the same connection until
    // ctx_guard is released.
    // Never call this while holding a ctx_lock (deadlock).
    Context* FindAndLock(uint64_t connection_id, std::unique_lock<std::mutex>& ctx_guard) {
        std::lock_guard<std::mutex> lock(table_lock_);
        auto found = table_.find(connection_id);
        if (found == table_.end()) {
            return nullptr;
        }
        ctx_guard = std::unique_lock<std::mutex>(found->second->ctx_lock);
        return found->second;
    }
private :
    // Lock order : table_lock_ first, then ctx_lock.
    std::mutex table_lock_;
    std::unordered_map<uint64_t, Context*> table_;
};

//-----------------------------------------------------------------------------
// The clients of a server that did not complete the handshake of TLS or WebSocket yet.
// Without a time limit, clients that connect and do nothing would stay forever.
// The same applies to clients that do not close the connection after DisconnectAfterSendById() :
// the server has another table for them.
class TlsHandshakeTable {
public :
    // Never call these while holding a ctx_lock (deadlock).
    // The time limit starts now.
    void Add(Context* ctx_ptr, int timeout_secs) {
        std::lock_guard<std::mutex> lock(table_lock_);
        ctx_ptr->tls_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(timeout_secs);
        table_.insert(std::make_pair(ctx_ptr->tls_deadline, ctx_ptr));
        count_ = table_.size();
    }
    // Must be called before the Context is reused or deleted.
    void Remove(Context* ctx_ptr) {
        std::lock_guard<std::mutex> lock(table_lock_);
        table_.erase(std::make_pair(ctx_ptr->tls_deadline, ctx_ptr));
        count_ = table_.size();
    }
    // The server has stopped.
    void Clear() {
        std::lock_guard<std::mutex> lock(table_lock_);
        table_.clear();
        count_ = 0;
    }
    // Invokes disconnect(Context*) once for every client that took too long.
    template <typename Func>
    void DisconnectExpired(Func disconnect) {
        if (count_ == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(table_lock_);
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        while (!table_.empty() && table_.begin()->first <= now) {
            disconnect(table_.begin()->second);
            table_.erase(table_.begin());
        }
        count_ = table_.size();
    }
private :
    // Lock order : table_lock_ first, then ctx_lock.
    std::mutex table_lock_;
    std::atomic<size_t> count_ {0}; // avoids the lock if the table is empty
    std::set<std::pair<std::chrono::steady_clock::time_point, Context*>> table_; // oldest first
};

//-----------------------------------------------------------------------------
// (file:function:line) of the log message
#define ASOCK_LOG_WHERE "("<<__FILE__<<":"<<__func__<<":"<<__LINE__<<") "

#if defined __APPLE__ || defined __linux__ 
#define ASOCK_COLOR_RED  "\x1B[31m"
#define ASOCK_COLOR_GREEN "\x1B[32m"
#define ASOCK_COLOR_BLUE "\x1B[34m"
#define ASOCK_COLOR_RESET "\x1B[0m"
#endif //__APPLE__ , __linux__

//-----------------------------------------------------------------------------
// Messages for debugging asock. They are printed only if ASOCK_DEBUG_PRINT is defined.
#ifdef ASOCK_DEBUG_PRINT
#if defined __APPLE__ || defined __linux__ 
#define ASOCK_DBG_LOG(x) std::cout<<ASOCK_LOG_WHERE << ASOCK_COLOR_BLUE<< x << ASOCK_COLOR_RESET << "\n"
#define ASOCK_DBG_ELOG(x) std::cerr<<ASOCK_LOG_WHERE << ASOCK_COLOR_RED<< x << ASOCK_COLOR_RESET << "\n"
#define ASOCK_DBG_GREEN_LOG(x) std::cout<<ASOCK_LOG_WHERE << ASOCK_COLOR_GREEN<< x << ASOCK_COLOR_RESET << "\n"
#define ASOCK_DBG_BLUE_LOG(x) std::cout<<ASOCK_LOG_WHERE << ASOCK_COLOR_BLUE<< x << ASOCK_COLOR_RESET << "\n"
#define ASOCK_DBG_RED_LOG(x) std::cout<<ASOCK_LOG_WHERE << ASOCK_COLOR_RED<< x << ASOCK_COLOR_RESET << "\n"
#endif //__APPLE__ , __linux__

//windows --> no color support
#ifdef WIN32
#define  ASOCK_DBG_LOG(x)  std::cout<<ASOCK_LOG_WHERE << x << "\n"
#define  ASOCK_DBG_ELOG(x) std::cerr<<ASOCK_LOG_WHERE << x << "\n"
#define ASOCK_DBG_GREEN_LOG(x) std::cout<<ASOCK_LOG_WHERE << x << "\n"
#define ASOCK_DBG_BLUE_LOG(x) std::cout<<ASOCK_LOG_WHERE << x << "\n"
#define ASOCK_DBG_RED_LOG(x) std::cout<<ASOCK_LOG_WHERE << x << "\n"
#endif // WIN32

#else // --- ASOCK_DEBUG_PRINT
#define  ASOCK_DBG_LOG(x)
#define  ASOCK_DBG_ELOG(x)
#define  ASOCK_DBG_RED_LOG(x)
#define  ASOCK_DBG_BLUE_LOG(x)
#define  ASOCK_DBG_GREEN_LOG(x)
#endif //ASOCK_DEBUG_PRINT

//-----------------------------------------------------------------------------
// These are always printed. ASOCK_LOG : stdout, ASOCK_ELOG : stderr (see PrintErrMsg()).
#define ASOCK_LOG(x)  std::cout<<ASOCK_LOG_WHERE << x << "\n"

#if defined __APPLE__ || defined __linux__ 
#define ASOCK_ELOG(x) do { std::ostringstream elog_stream; \
    elog_stream<<ASOCK_LOG_WHERE << "error : " << ASOCK_COLOR_RED<< x << ASOCK_COLOR_RESET << "\n"; \
    asock::PrintErrMsg(elog_stream.str()); } while(0)
#endif //__APPLE__ , __linux__

#ifdef WIN32
#define ASOCK_ELOG(x) do { std::ostringstream elog_stream; \
    elog_stream<<ASOCK_LOG_WHERE << x << "\n"; \
    asock::PrintErrMsg(elog_stream.str()); } while(0)
#endif //__APPLE__ , __linux__

/// @endcond
} //namespace asock
#endif

