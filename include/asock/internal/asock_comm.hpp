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
typedef struct  sockaddr_in SOCKADDR_IN ;
typedef struct  sockaddr    SOCKADDR ;
const size_t  DEFAULT_MAX_EVENT =100;
const size_t  MORE_TO_COME        =0;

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
#define HEADER_SIZE sizeof(ST_HEADER)
static_assert(HEADER_SIZE == 4, "the header is sent as it is : no padding is allowed");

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

const size_t  DEFAULT_BUFFER_SIZE = HEADER_SIZE + 1400 ;

// See SetServerThreadCount().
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

typedef struct _PENDING_SENT_ {
    char*       pending_sent_data ; 
    size_t      pending_sent_len  ;
    SOCKADDR_IN udp_remote_addr   ; //for udp pending sent 
} PENDING_SENT ;

// See SetSendBatching(). Collected packets are sent when they exceed this size.
const size_t MAX_SEND_BATCH_LEN = 64 * 1024;

// A thread handles the received data of one connection at a time,
// so one buffer per thread is enough.
inline std::vector<char>& GetSendBatchBuffer() {
    static thread_local std::vector<char> buffer;
    return buffer;
}

//-----------------------------------------------------------------------------
enum class EnumTlsResult {
    TLS_OK,
    TLS_NEED_MORE, // more data of the peer is necessary
    TLS_CLOSED,    // the peer closed the connection properly
    TLS_FAILED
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
    virtual bool PutEncrypted(const char* data, size_t len) = 0;
    // Call this until it does not return TLS_OK : nobody reports the rest.
    virtual EnumTlsResult Decrypt(char* buffer, size_t buffer_len, size_t* decrypted_len) = 0;
    virtual bool Encrypt(const char* data, size_t len) = 0;
    // Appends the data that must be sent to the peer, in this order.
    virtual bool TakeEncrypted(std::vector<char>* encrypted) = 0;
    // Tells the peer that no more data follows.
    virtual void Close() = 0;
    virtual std::string GetErrMsg() const = 0;
};

// Encrypted data is received in pieces of this size (at most).
const size_t TLS_RECV_LEN = 16 * 1024;

//-----------------------------------------------------------------------------
#if defined __APPLE__ || defined __linux__ 
typedef struct  sockaddr_un SOCKADDR_UN ;
typedef         socklen_t   SOCKLEN_T ;
typedef int SOCKET_T;
typedef struct _Context_ {
    SOCKET_T        socket  {-1};
#ifdef __linux__
    int             ep_fd   {-1}; // server only : epoll of the thread that handles this
#else
    int             kq_fd   {-1}; // server only : kqueue of the thread that handles this
#endif
    CumBuffer* GetBuffer() {
        return & recv_buffer;
    }
    CumBuffer       recv_buffer;
    std::mutex      ctx_lock ; 
    bool            is_packet_len_calculated {false};
    size_t          complete_packet_len {0} ;
    std::deque<PENDING_SENT> pending_send_deque ; 
    bool            is_sent_pending {false}; 
    std::atomic<bool> is_connected {false}; // read by user threads
    SOCKADDR_IN     udp_remote_addr {}; //for udp
    // not null while the received data is being handled with SetSendBatching(true)
    std::vector<char>* send_batch {nullptr};
    std::thread::id    send_batch_thread_id;
    // Memory used by the data that waits to be sent, see SetMaxPendingSendSize().
    std::atomic<size_t> pending_send_size {0};
    // See DisconnectById(). The server thread closes the connection as soon as it can.
    std::atomic<bool> is_disconnect_requested {false};
    // Set for each client connection of a TCP, IPC server. It is never used again, not
    // even by another server of this process. 0 : no connection. See SendDataById().
    uint64_t        connection_id {0};
    std::unique_ptr<TlsSession> tls; // nullptr : the data is not encrypted
    // Server only : the user does not know this connection until the handshake is completed.
    bool is_tls_handshaking {false};
    std::chrono::steady_clock::time_point tls_deadline; // see TlsHandshakeTable
} Context ;
#endif //__APPLE__ , __linux__

//-----------------------------------------------------------------------------
#ifdef WIN32
typedef int SOCKLEN_T ;
typedef     SOCKET SOCKET_T;

enum class EnumIOType {
    IO_ACCEPT,
    IO_SEND,
    IO_RECV,
    IO_QUIT,
    IO_UNKNOWN
};

typedef struct _PER_IO_DATA_ {
    OVERLAPPED  overlapped ;
    WSABUF      wsabuf;
    EnumIOType  io_type;
    char*       send_buffer {NULL}; // allocated address. wsabuf.buf moves if partially sent
    CumBuffer   cum_buffer;
    size_t      total_send_len {0} ;
    size_t      complete_recv_len {0} ;
    size_t      sent_len {0} ; //XXX
    bool        is_packet_len_calculated {false};
} PER_IO_DATA; //XXX 1200 bytes.... 

typedef struct _Context_ {
    SOCKET_T  socket{INVALID_SOCKET};
    SOCKET_T  sock_id_copy{INVALID_SOCKET};
    PER_IO_DATA* per_recv_io_ctx { NULL }; 
    std::mutex   ctx_lock ; 
    std::atomic<int>  recv_ref_cnt{ 0 }; 
    std::atomic<int>  send_ref_cnt{ 0 }; 
    CumBuffer* GetBuffer() {
        return & (per_recv_io_ctx->cum_buffer);
    }
    std::atomic<bool> is_connected {false}; // read by user threads
    SOCKADDR_IN  udp_remote_addr {}; //for udp
    SOCKLEN_T    udp_remote_addr_len {sizeof(SOCKADDR_IN)}; //must be valid until WSARecvFrom completes
    std::deque<PENDING_SENT> pending_send_deque ; //client¸¸ »ç¿ë
    bool         is_sent_pending {false}; 
    // not null while the received data is being handled with SetSendBatching(true)
    std::vector<char>* send_batch {nullptr};
    std::thread::id    send_batch_thread_id;
    // Memory used by the data that waits to be sent, see SetMaxPendingSendSize().
    std::atomic<size_t> pending_send_size {0};
    // See DisconnectById(). The server thread closes the connection as soon as it can.
    std::atomic<bool> is_disconnect_requested {false};
    // Set for each client connection of a TCP, IPC server. It is never used again, not
    // even by another server of this process. 0 : no connection. See SendDataById().
    uint64_t     connection_id {0};
    std::unique_ptr<TlsSession> tls; // nullptr : the data is not encrypted
    // Server only : the user does not know this connection until the handshake is completed.
    bool is_tls_handshaking {false};
    std::chrono::steady_clock::time_point tls_deadline; // see TlsHandshakeTable
    std::vector<char> tls_recv_buffer; //must be valid until WSARecv completes
} Context ;

#endif //WIN32

//-----------------------------------------------------------------------------
// See SetMaxPendingSendSize().
const size_t DEFAULT_MAX_PENDING_SEND_SIZE = 64 * 1024 * 1024;
// Every waiting packet needs this much memory in addition to its data (about).
// Without counting it, many tiny packets would use far more memory than the limit.
#ifdef WIN32
const size_t PENDING_SEND_ITEM_SIZE = sizeof(PER_IO_DATA) + 32;
#else
const size_t PENDING_SEND_ITEM_SIZE = sizeof(PENDING_SENT) + 32;
#endif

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
    explicit CallbackScope(const Context* ctx_ptr) : former_(Current()) {
        Current() = ctx_ptr;
    }
    ~CallbackScope() {
        Current() = former_;
    }
    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;
    static const Context*& Current() {
        static thread_local const Context* current = nullptr;
        return current;
    }
private :
    const Context* former_;
};

// Once per server object, otherwise every packet would print it.
class SendDataChecker {
public :
    void Check(const Context* ctx_ptr) {
        if (CallbackScope::Current() != ctx_ptr && !is_warned_.exchange(true)) {
            PrintErrMsg("asock warning : SendData() was called outside of the callbacks "
                        "of this connection. The data may go to another client if the "
                        "connection is closed. Keep Context::connection_id and use "
                        "SendDataById() instead. (reported once per server)\n");
        }
    }
private :
    std::atomic<bool> is_warned_{false};
};
#else
class CallbackScope {
public :
    explicit CallbackScope(const Context*) {}
};
class SendDataChecker {
public :
    void Check(const Context*) {}
};
#endif

//-----------------------------------------------------------------------------
// Finds the Context of a living connection by its id.
// A Context is used again for a new client, so its address does not identify a
// connection. The id does.
class ConnectionTable {
public :
    // The Context must be ready for sending.
    void Add(Context* ctx_ptr) {
        static std::atomic<uint64_t> last_id{0}; // shared by all servers
        std::lock_guard<std::mutex> lock(table_lock_);
        ctx_ptr->connection_id = ++last_id;
        table_[ctx_ptr->connection_id] = ctx_ptr;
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
    std::mutex table_lock_;
    std::unordered_map<uint64_t, Context*> table_;
};

//-----------------------------------------------------------------------------
// The clients of a server that did not complete the TLS handshake yet.
// Without a time limit, clients that connect and do nothing would stay forever.
class TlsHandshakeTable {
public :
    // Never call these while holding a ctx_lock (deadlock).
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
    std::mutex table_lock_;
    std::atomic<size_t> count_ {0};
    std::set<std::pair<std::chrono::steady_clock::time_point, Context*>> table_; // oldest first
};

//-----------------------------------------------------------------------------
#define LOG_WHERE "("<<__FILE__<<":"<<__func__<<":"<<__LINE__<<") "

#if defined __APPLE__ || defined __linux__ 
#define COLOR_RED  "\x1B[31m"
#define COLOR_GREEN "\x1B[32m"
#define COLOR_BLUE "\x1B[34m"
#define COLOR_RESET "\x1B[0m"
#endif //__APPLE__ , __linux__

//-----------------------------------------------------------------------------
#ifdef DEBUG_PRINT
#if defined __APPLE__ || defined __linux__ 
#define DBG_LOG(x) std::cout<<LOG_WHERE << COLOR_BLUE<< x << COLOR_RESET << "\n"
#define DBG_ELOG(x) std::cerr<<LOG_WHERE << COLOR_RED<< x << COLOR_RESET << "\n"
#define DBG_GREEN_LOG(x) std::cout<<LOG_WHERE << COLOR_GREEN<< x << COLOR_RESET << "\n"
#define DBG_BLUE_LOG(x) std::cout<<LOG_WHERE << COLOR_BLUE<< x << COLOR_RESET << "\n"
#define DBG_RED_LOG(x) std::cout<<LOG_WHERE << COLOR_RED<< x << COLOR_RESET << "\n"
#endif //__APPLE__ , __linux__

//windows --> no color support
#ifdef WIN32
#define  DBG_LOG(x)  std::cout<<LOG_WHERE << x << "\n"
#define  DBG_ELOG(x) std::cerr<<LOG_WHERE << x << "\n"
#define DBG_GREEN_LOG(x) std::cout<<LOG_WHERE << x << "\n"
#define DBG_BLUE_LOG(x) std::cout<<LOG_WHERE << x << "\n"
#define DBG_RED_LOG(x) std::cout<<LOG_WHERE << x << "\n"
#endif // WIN32

#else // --- DEBUG_PRINT
#define  DBG_LOG(x)
#define  DBG_ELOG(x)
#define  DBG_RED_LOG(x)
#define  DBG_BLUE_LOG(x)
#define  DBG_GREEN_LOG(x)
#endif //DEBUG_PRINT

//-----------------------------------------------------------------------------
#define LOG(x)  std::cout<<LOG_WHERE << x << "\n"

#if defined __APPLE__ || defined __linux__ 
#define ELOG(x) do { std::ostringstream elog_stream; \
    elog_stream<<LOG_WHERE << "error : " << COLOR_RED<< x << COLOR_RESET << "\n"; \
    asock::PrintErrMsg(elog_stream.str()); } while(0)
#endif //__APPLE__ , __linux__

#ifdef WIN32
#define ELOG(x) do { std::ostringstream elog_stream; \
    elog_stream<<LOG_WHERE << x << "\n"; \
    asock::PrintErrMsg(elog_stream.str()); } while(0)
#endif //__APPLE__ , __linux__

} //namespace asock
#endif

