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

#ifndef ASOCKWINBASE_HPP
#define ASOCKWINBASE_HPP

#include <cstdio>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include "asock_comm.hpp"
#include "asock_error.hpp"
#include "asock_file.hpp"
#include "asock_address.hpp"
#include "asock_socket_option.hpp"

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace asock {
/// The biggest value that SetMaxPacketLen() accepts. It fits into the 4 byte header.
const size_t MAX_PROTOCOL_DATA_LEN  = 999999999;
/// Packets larger than this are refused, see SetMaxPacketLen().
const size_t DEFAULT_MAX_PACKET_LEN = 64 * 1024 * 1024;
/// @cond INTERNAL
// OnCalculateDataLen() returns this if the connection must be closed.
const size_t INVALID_PACKET_LEN     = static_cast<size_t>(-1);

////////////////////////////////////////////////////////////////////////////////
/// @endcond
/// The functions that all servers and clients have.
class ASockWinBase : public ASockFileBase, public ASockOptionBase {
public :
    /// @cond INTERNAL
    virtual ~ASockWinBase() {};
    // Sets sock_usage_. The public classes override it.
    virtual void SetUsage()=0;
    //-------------------------------------------------------------------------
    // No function of the socket waits from now on.
    bool SetSocketNonBlocking(SOCKET_T sock_fd) {
        // If iMode = 0, blocking is enabled; 
        // If iMode != 0, non-blocking mode is enabled.
        unsigned long nMode = 1;
        int nResult = ioctlsocket(sock_fd, FIONBIO, &nMode);
        if (nResult != NO_ERROR) {
            BuildErrMsgString(WSAGetLastError());
            return  false;
        }
        return true;
    }
    //-------------------------------------------------------------------------
    // Sets max_data_len_, before the server is run / the client is connected.
    bool SetBufferCapacity(size_t max_data_len) {
        if(max_data_len<=0) {
            err_msg_ = " length is invalid";
            return false;
        }
        // The buffer must be able to hold at least one header.
        max_data_len_ = max_data_len < ASOCK_HEADER_SIZE ? ASOCK_HEADER_SIZE : max_data_len;
        return true;
    }
    /// @endcond
    //-------------------------------------------------------------------------
    /// Upper limit of the user data length of one packet, for send and receive.
    /// A peer announcing a larger packet is disconnected.
    /// Call this before running the server / connecting the client.
    /// @param max_packet_len  1 ~ MAX_PROTOCOL_DATA_LEN. Default : DEFAULT_MAX_PACKET_LEN
    /// @return false if max_packet_len is invalid
    bool SetMaxPacketLen(size_t max_packet_len) {
        if(max_packet_len == 0 || max_packet_len > MAX_PROTOCOL_DATA_LEN) {
            err_msg_ = "max packet length is invalid";
            return false;
        }
        max_packet_len_ = max_packet_len;
        return true;
    }
    //-------------------------------------------------------------------------
    /// Raw mode : asock neither adds nor expects the 4 byte header. Use it to communicate with
    /// programs that do not use asock (HTTP, Redis, your own protocol...). TCP, TLS, IPC only.
    /// Off by default. If both sides use asock, both must have the same setting.
    ///  - SendData(), SendDataById() and SendToServer() send exactly your bytes.
    ///  - OnRecvedRawData() gets the received bytes, instead of OnRecvedCompleteData(). They
    ///    arrive in arbitrary pieces : you decide where a message ends.
    ///    SetPacketDelimiter() and SetPacketLengthField() do that for simple formats.
    ///  - SetMaxPacketLen() limits what you leave unused in OnRecvedRawData().
    ///  - Files can not be sent : SendFileById() and SendFileToServer() return false.
    /// Call this before running the server / connecting the client.
    /// @param is_use  true : on
    void SetRawMode(bool is_use) {
        is_raw_mode_ = is_use;
    }
    //-------------------------------------------------------------------------
    /// Raw mode for protocols whose packets all end with the same bytes, for example "\r\n".
    /// This turns the raw mode on, see SetRawMode(). But you get complete packets :
    /// OnRecvedCompleteData() is invoked for each one, and not OnRecvedRawData(). Its data does not
    /// contain the delimiter, and its length is 0 if there is nothing in front of the delimiter.
    /// The delimiter is not added when you send : it is a part of your data.
    /// If a packet with its delimiter is larger than SetMaxPacketLen(), the connection is closed.
    /// This replaces SetPacketLengthField().
    /// Call this before running the server / connecting the client.
    /// @param delimiter  at least 1 byte. A zero byte : std::string(1, '\0')
    /// @return false if delimiter is empty
    bool SetPacketDelimiter(const std::string& delimiter) {
        if(delimiter.empty()) {
            err_msg_ = "packet delimiter is empty";
            return false;
        }
        packet_format_ = PacketFormat();
        packet_format_.delimiter = delimiter;
        is_raw_mode_ = true;
        return true;
    }
    //-------------------------------------------------------------------------
    /// Raw mode for protocols whose packets contain their length, always at the same position.
    /// This turns the raw mode on, see SetRawMode(). But you get complete packets :
    /// OnRecvedCompleteData() is invoked for each one, and not OnRecvedRawData(). Its data is the
    /// whole packet, with the length field and everything in front of it.
    /// The length is not added when you send : it is a part of your data.
    /// All packets must have this format, from the first byte of the connection. If the length of
    /// a packet is larger than SetMaxPacketLen() or too small, the connection is closed.
    /// This replaces SetPacketDelimiter().
    /// Call this before running the server / connecting the client.
    /// @param field  where the length is and what it counts. Default : the first 4 bytes, most
    ///        significant byte first, and they count everything behind them.
    /// @return false if a value of field is invalid
    bool SetPacketLengthField(const PacketLengthField& field) {
        const size_t uncounted_len = field.uncounted_len == ALL_UP_TO_LENGTH_FIELD ?
                                     field.offset + field.size : field.uncounted_len;
        if(field.size == 0 || field.size > 4 ||
           field.offset > MAX_PROTOCOL_DATA_LEN || uncounted_len > MAX_PROTOCOL_DATA_LEN) {
            err_msg_ = "packet length field is invalid";
            return false;
        }
        packet_format_ = PacketFormat();
        packet_format_.is_len_field_used = true;
        packet_format_.len_field = field;
        packet_format_.len_field.uncounted_len = uncounted_len;
        is_raw_mode_ = true;
        return true;
    }
    //-------------------------------------------------------------------------
    /// Upper limit of the memory for data that waits to be sent, for each connection.
    /// Data waits if the peer receives more slowly than you send.
    /// If a packet does not fit, SendData(), SendDataById() and SendToServer() return
    /// false and nothing of this packet is sent. The connection stays open : try again
    /// in OnSendReady(), drop the packet or close the connection.
    /// If nothing is waiting, a packet is always accepted, even if it is larger.
    /// Call this before running the server / connecting the client.
    /// @param max_pending_send_size  bytes. Default : DEFAULT_MAX_PENDING_SEND_SIZE.
    ///        0 : no limit. The memory grows as long as the peer does not receive.
    void SetMaxPendingSendSize(size_t max_pending_send_size) {
        max_pending_send_size_ = max_pending_send_size;
    }
    //-------------------------------------------------------------------------
    /// Collects the packets sent within the receive callback, and sends them at once.
    /// TCP, TLS, IPC only. Off by default.
    /// Turn it on only if all of these are true :
    ///  - you answer within the receive callback, on the same connection
    ///  - the peer sends many small packets without waiting for each answer
    ///    (so one recv can return several packets at once),
    ///    or you send several small packets within one callback
    ///  - the callback is short, and does not wait for anything (especially the peer)
    ///
    /// The collected packets are sent as soon as your callback has returned for every
    /// packet that arrived together (in one recv). ASock does not wait for more packets
    /// to arrive, and it does not wait until 64KB are collected.
    /// They are sent before that if the next packet would make the collected data larger
    /// than 64KB (MAX_SEND_BATCH_LEN, including the headers).
    /// A packet larger than 64KB is not collected, it is sent immediately.
    /// Packets sent by other threads or outside of the callback are sent immediately.
    /// The order of the packets does not change.
    /// SendData() returns true for a collected packet. If sending fails later, the
    /// connection is closed and the disconnected callback is invoked.
    /// Call this before running the server / connecting the client.
    /// @param is_use  true : on
    void SetSendBatching(bool is_use) {
        is_send_batching_ = is_use;
    }
    //-------------------------------------------------------------------------
    /// The reason of the last error of this object.
    /// Another thread may have replaced it since your call failed.
    /// @return empty if there was no error
    std::string GetLastErrMsg(){
        return err_msg_; 
    }
    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for received packets.
    /// It is invoked instead of OnRecvedCompleteData(), see there for the details.
    /// Call this before running the server / connecting the client.
    /// @param cb  (context, data, length of the data). Its return value is ignored.
    /// @return false if cb is null
    bool SetCbOnRecvedCompletePacket(std::function<bool(Context*,const char* const,size_t)> cb) {
        //for composition usage 
        if(cb != nullptr) {
            cb_on_recved_complete_packet_ = cb;
        } else {
            err_msg_ = "callback is null";
            return false;
        }
        return true;
    }
    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for received data, for SetRawMode(true).
    /// It is invoked instead of OnRecvedRawData(), see there for the details.
    /// Call this before running the server / connecting the client.
    /// @param cb  (context, data, length of the data). Returns how many bytes it has used.
    /// @return false if cb is null
    bool SetCbOnRecvedRawData(std::function<size_t(Context*,const char* const,size_t)> cb) {
        if(cb != nullptr) {
            cb_on_recved_raw_data_ = cb;
        } else {
            err_msg_ = "callback is null";
            return false;
        }
        return true;
    }
    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for sending again after a packet was refused.
    /// It is invoked instead of OnSendReady(), see there for the details.
    /// Call this before running the server / connecting the client.
    /// @return false if cb is null
    bool SetCbOnSendReady(std::function<void(Context*)> cb) {
        if(cb != nullptr) {
            cb_on_send_ready_ = cb;
        } else {
            err_msg_ = "callback is null";
            return false;
        }
        return true;
    }
    /// @cond INTERNAL
    HANDLE  handle_completion_port_ {NULL}; // server only

protected :
    // The initial size of the receive buffers, it grows if a packet is larger.
    // UDP : it does not grow, this is the maximum size of a datagram with the header.
    size_t  max_data_len_ {0};
    size_t  max_packet_len_ {DEFAULT_MAX_PACKET_LEN}; // see SetMaxPacketLen()
    bool    is_raw_mode_ {false}; // see SetRawMode()
    // raw mode only : see SetPacketDelimiter(), SetPacketLengthField()
    PacketFormat packet_format_;
    bool    is_websocket_ {false}; // server only : see ASockWebSocketServer
    size_t  max_pending_send_size_ {DEFAULT_MAX_PENDING_SEND_SIZE}; // see SetMaxPendingSendSize()
    bool    is_send_batching_ {false}; // see SetSendBatching()
    bool    is_winsock_init_ {false}; // see InitWinsock()
    // TCP, UDP or IPC, server or client. TLS uses the values of TCP.
    ENUM_SOCK_USAGE sock_usage_ {asock::SOCK_USAGE_UNKNOWN};
    // nullptr : OnRecvedCompleteData() is invoked instead.
    std::function<bool(Context*,const char* const,size_t)>cb_on_recved_complete_packet_{nullptr};
    // nullptr : OnSendReady() is invoked instead.
    std::function<void(Context*)> cb_on_send_ready_ {nullptr};
    // nullptr : OnRecvedRawData() is invoked instead.
    std::function<size_t(Context*,const char* const,size_t)> cb_on_recved_raw_data_ {nullptr};
    // UDP server only : it has one socket, so one Context is enough.
    Context* udp_server_ctx_ptr = nullptr;

    //-------------------------------------------------------------------------
    //for udp server, client only
    // Enlarges the buffers of the socket if they are smaller than the largest possible datagram,
    // or than max_data_len_.
    bool SetSockoptSndRcvBufUdp(SOCKET_T socket) {
        int opt_cur = 0;
        int opt_len = sizeof(int);
        int opt_cur_max_msg_size = 0;
        //--------------
        if (getsockopt(socket, SOL_SOCKET, SO_MAX_MSG_SIZE, 
                       (char*)&opt_cur_max_msg_size, &opt_len) == -1) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        int opt_val = (int)max_data_len_ > opt_cur_max_msg_size ?
                      (int)max_data_len_ : opt_cur_max_msg_size;
        ASOCK_DBG_LOG("curr SO_MAX_MSG_SIZE = " << opt_cur_max_msg_size );
        ASOCK_DBG_LOG("max_data_len_ = " << max_data_len_ );
        ASOCK_DBG_LOG("max val = " << opt_val );
        //--------------
        if (getsockopt(socket, SOL_SOCKET, SO_SNDBUF, (char*) &opt_cur, 
                       (SOCKLEN_T*)&opt_len) == -1) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        ASOCK_DBG_LOG("curr SO_SNDBUF = " << opt_cur );
        if (opt_val > opt_cur) {
            if (setsockopt(socket, SOL_SOCKET, SO_SNDBUF, (char*)&opt_val, 
                           sizeof(opt_val)) == -1) {
            BuildErrMsgString(WSAGetLastError());
                return false;
            }
            ASOCK_DBG_LOG("set SO_SNDBUF = " << opt_val );
        }
        //--------------
        if (getsockopt(socket, SOL_SOCKET, SO_RCVBUF, (char*) & opt_cur, 
                       (SOCKLEN_T*)&opt_len) == -1) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        ASOCK_DBG_LOG("curr SO_RCVBUF = " << opt_cur);
        if (opt_val > opt_cur) {
            if (setsockopt(socket, SOL_SOCKET, SO_RCVBUF, (char*)&opt_val, 
                           sizeof(opt_val)) == -1) {
            BuildErrMsgString(WSAGetLastError());
                return false;
            }
            ASOCK_DBG_LOG("set SO_RCVBUF = " << opt_val );
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // Must be called before any other function of winsock.
    bool InitWinsock() {
        if (is_winsock_init_) {
            return true; // WSAStartup / WSACleanup calls must be paired
        }
        WSADATA wsa_data;
        int nResult = WSAStartup(MAKEWORD(2, 2), & wsa_data);
        if (nResult != 0) {
            BuildErrMsgString(nResult);
            return false;
        }
        if (LOBYTE(wsa_data.wVersion) != 2 || HIBYTE(wsa_data.wVersion) != 2) {
            err_msg_ = "Could not find a usable version of Winsock.dll";
            WSACleanup();
            return false;
        }
        is_winsock_init_ = true;
        return true;
    }

    //-------------------------------------------------------------------------
    // Called by the destructors, after all sockets are closed.
    void ReleaseWinsock() {
        if (is_winsock_init_) {
            WSACleanup();
            is_winsock_init_ = false;
        }
    }

    //-------------------------------------------------------------------------
    // Sets err_msg_ to the description of a windows error code.
    void BuildErrMsgString(int err_no) {
        LPSTR msg_buf = NULL;
        // FormatMessageA : works regardless of the UNICODE setting
        DWORD msg_len = FormatMessageA(
                      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                      FORMAT_MESSAGE_IGNORE_INSERTS,
                      NULL, (DWORD)err_no, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                      (LPSTR)&msg_buf, 0, NULL);
        std::string msg = std::string("(") + std::to_string(err_no) + std::string(") ");
        if (msg_len > 0 && msg_buf != NULL) {
            msg += msg_buf;
        }
        if (msg_buf != NULL) {
            LocalFree(msg_buf);
        }
        err_msg_ = msg;
    }

    //-------------------------------------------------------------------------
    // One line, for a message that contains more than this.
    std::string GetErrorText(int err_no) {
        ErrMsgRecorder recorder;
        BuildErrMsgString(err_no);
        std::string text = recorder.GetMsg();
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n')) {
            text.pop_back();
        }
        return text;
    }

    //-------------------------------------------------------------------------
    // See ASockErrorBase.
    bool IsServer() const override {
        return sock_usage_ == SOCK_USAGE_TCP_SERVER || sock_usage_ == SOCK_USAGE_UDP_SERVER ||
               sock_usage_ == SOCK_USAGE_IPC_SERVER;
    }

    //-------------------------------------------------------------------------
    // The peer has closed the connection, or this side did : the disconnected callback tells it.
    // The error code has other values if there is a real problem, for example with the network.
    static bool IsClosedByPeer(int err) {
        return err == WSAECONNRESET || err == WSAECONNABORTED || err == WSAESHUTDOWN ||
               err == WSAENOTCONN || err == ERROR_NETNAME_DELETED ||
               err == ERROR_CONNECTION_ABORTED || err == ERROR_BROKEN_PIPE ||
               err == ERROR_OPERATION_ABORTED;
    }

    //-------------------------------------------------------------------------
    // TCP, IPC only. Sending or receiving has failed, the connection must be closed.
    // what : "send" or "recv". err : the windows error code
    void KeepSocketError(Context* ctx_ptr, const std::string& where, const std::string& what,
                         int err) {
        const std::string err_msg = what + " error [" + GetErrorText(err) + "]";
        err_msg_ = err_msg;
        if (!IsClosedByPeer(err)) {
            SetCloseReason(ctx_ptr, where, err_msg);
        }
    }

    //-------------------------------------------------------------------------
    // Must be checked before a packet is accepted. Sets err_msg_ if it is invalid.
    bool IsValidSendLen(const char* data_ptr, size_t len) {
        if(len > max_packet_len_ || (data_ptr == nullptr && len > 0)) {
            err_msg_ = "send error [invalid data or length : " + std::to_string(len) + "]";
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // WebSocket only. Gives a complete message to the user.
    void GiveCompleteData(Context* ctx_ptr, const char* data, size_t len) {
        if(cb_on_recved_complete_packet_ != nullptr) {
            cb_on_recved_complete_packet_(ctx_ptr, data, len);
        } else {
            OnRecvedCompleteData(ctx_ptr, data, len);
        }
    }

    //-------------------------------------------------------------------------
    // Overridden by the TLS classes.
    // Prepares the certificates. No other thread is running.
    // returns false if it failed, err_msg_ is set.
    virtual bool InitTls() {
        return true;
    }
    // tls stays nullptr without TLS. Called by several threads at once.
    // returns false if it failed, err_msg_ is set.
    virtual bool CreateTlsSession(std::unique_ptr<TlsSession>* /*tls*/) {
        return true;
    }
    // Server only. ctx_lock is not held.
    // Called once by the thread that handles this connection : the user is notified now.
    virtual void OnTlsHandshakeCompleted(Context* /*ctx_ptr*/) {}

    //-------------------------------------------------------------------------
    // TLS only. ctx_lock must be held. Sends what the session has for the peer.
    // returns false if the connection is broken
    bool SendEncrypted(Context* ctx_ptr) {
        std::vector<char> encrypted;
        if (!ctx_ptr->tls->TakeEncrypted(&encrypted)) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, ctx_ptr->tls->GetErrMsg());
            shutdown(ctx_ptr->socket, SD_BOTH);
            return false;
        }
        return encrypted.empty() || SendBatch(ctx_ptr, encrypted.data(), encrypted.size());
    }

    //-------------------------------------------------------------------------
    // TLS only. ctx_lock must be held.
    // The peer needs everything that was encrypted : if this fails, the connection is broken.
    bool EncryptAndSend(Context* ctx_ptr, const char* data, size_t len) {
        if (!ctx_ptr->tls->Encrypt(data, len)) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, ctx_ptr->tls->GetErrMsg());
            shutdown(ctx_ptr->socket, SD_BOTH);
            return false;
        }
        return SendEncrypted(ctx_ptr);
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. Call this before closing the socket. Has no effect without TLS.
    // Tells the peer that this is the end, if that is possible without waiting.
    void CloseTls(Context* ctx_ptr) {
        if (ctx_ptr->tls == nullptr || ctx_ptr->pending_send_size != 0) {
            return;
        }
        std::vector<char> encrypted;
        ctx_ptr->tls->Close();
        if (ctx_ptr->tls->TakeEncrypted(&encrypted) && !encrypted.empty()) {
            // The connection may be broken already : ignore errors.
            if (send(ctx_ptr->socket, encrypted.data(), (int)encrypted.size(), 0) < 0) {
                ASOCK_DBG_LOG("close_notify was not sent");
            }
        }
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. Must be checked before a packet is accepted.
    // Would a packet of this length exceed the limit of SetMaxPendingSendSize()? If so, it is
    // refused, and OnSendReady() is invoked later.
    // Never if nothing is waiting.
    bool IsPendingSendFull(Context* ctx_ptr, size_t len) {
        const size_t pending_size = ctx_ptr->pending_send_size;
        if (max_pending_send_size_ == 0 || pending_size == 0) {
            return false;
        }
        // The collected packets were already accepted, they will be waiting too.
        const size_t batch_len = ctx_ptr->send_batch ? ctx_ptr->send_batch->size() : 0;
        if (pending_size + batch_len + GetHeaderLen() + len + PENDING_SEND_ITEM_SIZE <=
            max_pending_send_size_) {
            return false;
        }
        err_msg_ = "send error [too much data is waiting to be sent]";
        if (sock_usage_ != SOCK_USAGE_UDP_SERVER && sock_usage_ != SOCK_USAGE_UDP_CLIENT) {
            // If it was refused although there is much room, wait until nothing is waiting.
            const size_t half_size = max_pending_send_size_ / 2;
            ctx_ptr->is_send_refused = true;
            ctx_ptr->send_ready_size = pending_size > half_size ? half_size : 0;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. Drops the data that is waiting to be sent.
    static void ClearPendingSend(Context* ctx_ptr) {
        while(!ctx_ptr->pending_send_deque.empty() ) {
            delete [] ctx_ptr->pending_send_deque.front().pending_sent_data;
            ctx_ptr->pending_send_deque.pop_front();
        }
        ctx_ptr->is_sent_pending = false;
        ctx_ptr->pending_send_size = 0;
        ctx_ptr->is_send_refused = false;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. If this fails, the connection must be shut down.
    // Sends data that is complete already (with the headers, for TLS encrypted).
    // Overridden by the server and the client.
    virtual bool SendBatch(Context* ctx_ptr, const char* data, size_t len) = 0;

    //-------------------------------------------------------------------------
    // Collects the packets that are sent while this object exists.
    // Does nothing if SetSendBatching() is off.
    class SendBatchScope {
    public :
        SendBatchScope(ASockWinBase* owner, Context* ctx_ptr)
            : owner_(owner), ctx_ptr_(owner->is_send_batching_ ? ctx_ptr : nullptr) {
            if (ctx_ptr_ != nullptr) {
                std::lock_guard<std::mutex> lock(ctx_ptr_->ctx_lock);
                GetSendBatchBuffer().clear();
                ctx_ptr_->send_batch = &GetSendBatchBuffer();
                ctx_ptr_->send_batch_thread_id = std::this_thread::get_id();
            }
        }
        ~SendBatchScope() {
            if (ctx_ptr_ != nullptr) {
                std::lock_guard<std::mutex> lock(ctx_ptr_->ctx_lock);
                owner_->FlushSendBatch(ctx_ptr_);
                ctx_ptr_->send_batch = nullptr;
            }
        }
        SendBatchScope(const SendBatchScope&) = delete;
        SendBatchScope& operator=(const SendBatchScope&) = delete;
    private :
        ASockWinBase* owner_;
        Context* ctx_ptr_;
    };

    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // is_batched : true if there is nothing more to do for this packet
    // returns false if the connection is broken
    // Adds the packet to the collected ones, if this thread is collecting (see SendBatchScope).
    bool AddToSendBatch(Context* ctx_ptr, const ST_HEADER& header,
                        const char* data_ptr, size_t len, bool* is_batched) {
        *is_batched = false;
        std::vector<char>* batch = ctx_ptr->send_batch;
        if (batch == nullptr) {
            return true;
        }
        const size_t total_len = GetHeaderLen() + len;
        const bool is_batch_thread =
            ctx_ptr->send_batch_thread_id == std::this_thread::get_id();
        if (!is_batch_thread || batch->size() + total_len > MAX_SEND_BATCH_LEN) {
            // The collected packets must be sent before this one.
            if (!FlushSendBatch(ctx_ptr)) {
                return false;
            }
        }
        if (!is_batch_thread || total_len > MAX_SEND_BATCH_LEN) {
            return true; // send it directly
        }
        batch->insert(batch->end(), header.data_len, header.data_len + GetHeaderLen());
        if (len > 0) {
            batch->insert(batch->end(), data_ptr, data_ptr + len);
        }
        *is_batched = true;
        return true;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // returns false if the connection is broken
    // Sends the collected packets now.
    bool FlushSendBatch(Context* ctx_ptr) {
        std::vector<char>* batch = ctx_ptr->send_batch;
        if (batch == nullptr || batch->empty()) {
            return true;
        }
        const bool is_ok = ctx_ptr->tls != nullptr ?
                           EncryptAndSend(ctx_ptr, batch->data(), batch->size()) :
                           SendBatch(ctx_ptr, batch->data(), batch->size());
        batch->clear();
        return is_ok;
    }

    //-------------------------------------------------------------------------
    // SetRawMode(true) : the packets have no header.
    size_t GetHeaderLen() const {
        return is_raw_mode_ ? 0 : ASOCK_HEADER_SIZE;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. TCP, IPC only, and no former send may be outstanding.
    // Sends the header and the data without copying them into one buffer.
    // The socket is non-blocking : this never waits.
    // returns the number of bytes sent. The caller must send the rest.
    size_t TrySendNow(SOCKET_T sock, ST_HEADER& header, const char* data_ptr, size_t len) const {
        WSABUF parts[2];
        parts[0].buf = header.data_len;
        parts[0].len = (ULONG)GetHeaderLen();
        parts[1].buf = const_cast<char*>(data_ptr); // it is not modified
        parts[1].len = (ULONG)len;
        DWORD sent_len = 0;
        // without OVERLAPPED : no completion is reported
        if (WSASend(sock, parts, (len > 0) ? 2 : 1, &sent_len, 0, NULL, NULL) != 0) {
            return 0;
        }
        return sent_len;
    }

    //-------------------------------------------------------------------------
    // TLS only. Handles data that was received from the socket.
    // returns false if this connection must be closed
    bool HandleEncryptedData(Context* ctx_ptr, const char* data, size_t len) {
        bool is_handshake_completed = false;
        {//lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            if (!ctx_ptr->tls->PutEncrypted(data, len)) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE, ctx_ptr->tls->GetErrMsg());
                return false;
            }
            if (ctx_ptr->is_tls_handshaking) {
                const EnumTlsResult result = ctx_ptr->tls->Handshake();
                if (result == EnumTlsResult::TLS_FAILED) {
                    SetCloseReason(ctx_ptr, ASOCK_WHERE, ctx_ptr->tls->GetErrMsg());
                }
                // If it failed, this tells the peer why.
                if (!SendEncrypted(ctx_ptr) || !ctx_ptr->is_connected) {
                    return false;
                }
                if (result == EnumTlsResult::TLS_NEED_MORE) {
                    return true;
                }
                if (result != EnumTlsResult::TLS_OK) {
                    return false;
                }
                ctx_ptr->is_tls_handshaking = false;
                is_handshake_completed = true;
            }
        }
        if (is_handshake_completed) {
            OnTlsHandshakeCompleted(ctx_ptr);
        }
        return HandleDecryptedData(ctx_ptr);
    }

    //-------------------------------------------------------------------------
    // TLS only. Decrypts everything that is available, and handles the packets.
    // returns false if this connection must be closed
    bool HandleDecryptedData(Context* ctx_ptr) {
        while (true) {
            if (ctx_ptr->is_disconnect_requested) {
                return false; // DisconnectById() was called
            }
            if (ctx_ptr->is_disconnect_after_send) {
                return true; // the rest is not used, see DisconnectAfterSendById()
            }
            if (!ctx_ptr->is_connected) {
                return true; // Disconnect() was called in the callback
            }
            CumBuffer* buffer = ctx_ptr->GetBuffer();
            if (buffer->GetCumulatedLen() == 0) {
                buffer->ReSet();
            }
            if (buffer->GetLinearFreeSpace() == 0) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE, "no linear free space left");
                return false;
            }
            EnumTlsResult result = EnumTlsResult::TLS_OK;
            {//lock scope
                std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
                // Every call returns the data of one record only : fill the buffer first,
                // otherwise send batching has nothing to collect.
                while (result == EnumTlsResult::TLS_OK && buffer->GetLinearFreeSpace() > 0) {
                    size_t decrypted_len = 0;
                    result = ctx_ptr->tls->Decrypt(buffer->GetLinearAppendPtr(),
                                                   (size_t)buffer->GetLinearFreeSpace(),
                                                   &decrypted_len);
                    buffer->IncreaseData(decrypted_len);
                }
                if (result == EnumTlsResult::TLS_FAILED) {
                    SetCloseReason(ctx_ptr, ASOCK_WHERE, ctx_ptr->tls->GetErrMsg());
                }
                // for example the answer to a key update
                if (!SendEncrypted(ctx_ptr)) {
                    return false;
                }
            }
            if (!HandleRecvedPackets(ctx_ptr)) {
                return false;
            }
            if (result == EnumTlsResult::TLS_NEED_MORE) {
                return true;
            }
            if (result != EnumTlsResult::TLS_OK) {
                return false; // closed by the peer, or an error
            }
        } //while
    }

    //-------------------------------------------------------------------------
    // returns false if this connection must be closed
    // TCP, IPC only. bytes_transferred bytes were received into the receive buffer (for TLS into
    // tls_recv_buffer). Invokes the callback for every complete packet.
    bool RecvData(size_t /*worker_id*/, Context* ctx_ptr, DWORD bytes_transferred) {
        if (ctx_ptr->is_disconnect_requested) {
            return false; // DisconnectById() was called
        }
        if (ctx_ptr->is_disconnect_after_send) {
            // Nobody needs what the peer still sends. But it must be received : if a socket with
            // unread data is closed, the peer may lose what was sent to it.
            ctx_ptr->GetBuffer()->ReSet();
            return true;
        }
        if (ctx_ptr->tls != nullptr) {
            return HandleEncryptedData(ctx_ptr, ctx_ptr->tls_recv_buffer.data(), bytes_transferred);
        }
        //ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket <<
		//  " / capacity : " << ctx_ptr->GetBuffer()->GetCapacity() <<
		//  " / total free : " << ctx_ptr->GetBuffer()->GetTotalFreeSpace() <<
		//  " / linear free : " << ctx_ptr->GetBuffer()->GetLinearFreeSpace() <<
		//  " / cumulated : " << ctx_ptr->GetBuffer()->GetCumulatedLen());

        ctx_ptr->GetBuffer()->IncreaseData(bytes_transferred);
        return HandleRecvedPackets(ctx_ptr);
    }

    //-------------------------------------------------------------------------
    // SetRawMode(true) only. Invokes the callback until it needs more data or nothing is left.
    // The end of a packet is found by packet_format_ if it is set, otherwise by the user.
    // What is left is moved to the front of the buffer, and there is always free space behind it :
    // the next data is received there, so the user always gets the data in one piece.
    // returns false if this connection must be closed
    bool HandleRecvedRawData(Context* ctx_ptr) {
        CumBuffer* buffer = ctx_ptr->GetBuffer();
        while(buffer->GetCumulatedLen() > 0) {
            const size_t len = buffer->GetCumulatedLen();
            const char* data = buffer->GetContiguousData(len);
            size_t used_len = 0;
            if(packet_format_.IsSet()) {
                if(!packet_format_.GetPacketLen(data, len, max_packet_len_,
                                                &ctx_ptr->searched_len, &used_len)) {
                    SetCloseReason(ctx_ptr, ASOCK_WHERE,
                                   "raw mode error [packet length is invalid or too large]");
                    return false;
                }
                if(used_len == asock::MORE_TO_COME) {
                    break; // need to recv more
                }
                const size_t data_len = used_len - packet_format_.delimiter.length();
                if(cb_on_recved_complete_packet_ != nullptr) {
                    cb_on_recved_complete_packet_(ctx_ptr, data, data_len);
                } else {
                    OnRecvedCompleteData(ctx_ptr, data, data_len);
                }
            } else if(cb_on_recved_raw_data_ != nullptr) {
                used_len = cb_on_recved_raw_data_(ctx_ptr, data, len);
            } else {
                used_len = OnRecvedRawData(ctx_ptr, data, len);
            }
            if(ctx_ptr->is_disconnect_requested) {
                return false; // DisconnectById() was called
            }
            if(ctx_ptr->is_disconnect_after_send) {
                buffer->ReSet();
                return true; // DisconnectAfterSendById() was called
            }
            if(!ctx_ptr->is_connected) {
                return true; // Disconnect() was called in the callback
            }
            if(used_len > len) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE,
                               "raw mode error [the callback has returned more than it was given]",
                               EnumErrorLevel::LEVEL_ERROR);
                return false;
            }
            if(used_len == 0) {
                break; // need to recv more
            }
            buffer->ConsumeData(used_len);
        }
        if(buffer->GetCumulatedLen() == 0) {
            return true;
        }
        if(buffer->GetCumulatedLen() >= max_packet_len_) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE,
                           "raw mode error [too much received data is unused]");
            return false;
        }
        buffer->MoveToFront(buffer->GetCapacity());
        if(buffer->GetLinearFreeSpace() == 0) {
            const size_t doubled_len = buffer->GetCapacity() * 2;
            if(!buffer->IncreaseBufferAndCopyExisting(
                    doubled_len < max_packet_len_ ? doubled_len : max_packet_len_)) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE, buffer->GetErrMsg(),
                               EnumErrorLevel::LEVEL_ERROR);
                return false;
            }
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // Invokes the callback for every complete packet in the receive buffer.
    // returns false if this connection must be closed
    bool HandleRecvedPackets(Context* ctx_ptr) {
        SendBatchScope send_batch_scope(this, ctx_ptr);
        CallbackScope callback_scope(ctx_ptr);
        if(is_raw_mode_) {
            return HandleRecvedRawData(ctx_ptr);
        }
        while (ctx_ptr->per_recv_io_ctx->cum_buffer.GetCumulatedLen()) {
            if (!ctx_ptr->per_recv_io_ctx->is_packet_len_calculated){ 
                //only when calculation is necessary
                ctx_ptr->per_recv_io_ctx->complete_recv_len = OnCalculateDataLen(ctx_ptr);
                if (ctx_ptr->per_recv_io_ctx->complete_recv_len == INVALID_PACKET_LEN) {
                    return false; // protocol error : close this connection
                }
                ctx_ptr->per_recv_io_ctx->is_packet_len_calculated = true;
            }
            if (ctx_ptr->per_recv_io_ctx->complete_recv_len == asock::MORE_TO_COME) {
                ctx_ptr->per_recv_io_ctx->is_packet_len_calculated = false;
                return true; //need to recv more
            } else if (ctx_ptr->per_recv_io_ctx->complete_recv_len > 
                       ctx_ptr->per_recv_io_ctx->cum_buffer.GetCumulatedLen()) {
                return true; //need to recv more
            } else {
                //got complete packet 
                const size_t packet_len = ctx_ptr->per_recv_io_ctx->complete_recv_len;
                //ASOCK_LOG("got complete packet:" << packet_len - ASOCK_HEADER_SIZE);
                // Usually the user gets the data in the receive buffer directly.
                // Nothing is received into it until the callback returns.
                std::unique_ptr<char[]> copied_packet;
                const char* complete_packet_data =
                    ctx_ptr->per_recv_io_ctx->cum_buffer.GetContiguousData(packet_len);
                if (complete_packet_data != nullptr) {
                    ctx_ptr->per_recv_io_ctx->cum_buffer.ConsumeData(packet_len);
                } else {
                    // It wraps around the end of the buffer : copy it.
                    copied_packet.reset(new (std::nothrow) char [packet_len]);
                    if (copied_packet == nullptr) {
                        SetCloseReason(ctx_ptr, ASOCK_WHERE, "mem alloc failed",
                                       EnumErrorLevel::LEVEL_ERROR);
                        return false;
                    }
                    if (cumbuffer::OP_RSLT_OK !=
                        ctx_ptr->per_recv_io_ctx->cum_buffer.GetData(
                            packet_len, copied_packet.get())) {
                        //error !
                        SetCloseReason(ctx_ptr, ASOCK_WHERE,
                                       ctx_ptr->per_recv_io_ctx->cum_buffer.GetErrMsg(),
                                       EnumErrorLevel::LEVEL_ERROR);
                        ctx_ptr->per_recv_io_ctx->is_packet_len_calculated = false;
                        return false;
                    }
                    complete_packet_data = copied_packet.get();
                }
                if (IsFileFrame(ParseHeader(complete_packet_data))) {
                    if (!HandleFileFrame(ctx_ptr, complete_packet_data + ASOCK_HEADER_SIZE,
                                         packet_len - ASOCK_HEADER_SIZE)) {
                        return false; // protocol error : close this connection
                    }
                } else if (cb_on_recved_complete_packet_ != nullptr) {
                    //invoke user specific callback
                    cb_on_recved_complete_packet_(ctx_ptr, 
                                                  complete_packet_data+ASOCK_HEADER_SIZE , 
                                                  ctx_ptr->per_recv_io_ctx->complete_recv_len-ASOCK_HEADER_SIZE);
                } else {
                    //invoke user specific implementation
                    OnRecvedCompleteData(ctx_ptr, complete_packet_data+ASOCK_HEADER_SIZE, 
                                         ctx_ptr->per_recv_io_ctx->complete_recv_len-ASOCK_HEADER_SIZE);
                }
                ctx_ptr->per_recv_io_ctx->is_packet_len_calculated = false;
                if (ctx_ptr->is_disconnect_requested) {
                    return false; // DisconnectById() was called
                }
                if (ctx_ptr->is_disconnect_after_send) {
                    ctx_ptr->GetBuffer()->ReSet();
                    return true; // DisconnectAfterSendById() was called
                }
                if (!ctx_ptr->is_connected) {
                    return true; // Disconnect() was called in the callback
                }
            }
        } //while
        return true;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // Was a packet refused, and is there room again?
    static bool IsSendReady(Context* ctx_ptr) {
        return ctx_ptr->is_send_refused && ctx_ptr->is_connected &&
               !ctx_ptr->is_disconnect_requested && !ctx_ptr->is_disconnect_after_send &&
               ctx_ptr->pending_send_size <= ctx_ptr->send_ready_size;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must not be held. Call this after waiting data was sent. Only the thread that
    // may invoke the callbacks of this connection calls it.
    // Invokes the callback if IsSendReady().
    void NotifySendReady(Context* ctx_ptr) {
        {//lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            if (!IsSendReady(ctx_ptr)) {
                return;
            }
            ctx_ptr->is_send_refused = false; // the callback may send, and be refused again
        }
        CallbackScope callback_scope(ctx_ptr);
        if (cb_on_send_ready_ != nullptr) {
            cb_on_send_ready_(ctx_ptr);
        } else {
            OnSendReady(ctx_ptr);
        }
    }

    //-------------------------------------------------------------------------
    // See ASockOptionBase.
    void SetOptionErrMsg(const std::string& err_msg) override {
        err_msg_ = err_msg;
    }
    // returns false if the system refuses one of them, err_msg_ is set.
    bool ApplySocketOptions(SOCKET_T sock, const std::vector<SocketOption>& options) {
        for (const SocketOption& option : options) {
            if (!SetOption(sock, option)) {
                err_msg_ = "setsockopt error [" + option.text + " : " + GetErrorText(WSAGetLastError()) + "]";
                return false;
            }
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // See ASockFileBase.
    void SetFileErrMsg(const std::string& err_msg) override {
        err_msg_ = err_msg;
    }
    bool SendFileFrames(Context* ctx_ptr, const std::vector<char>& frames) override {
        // Both must be large : a packet may exceed the limit too, see IsPendingSendFull().
        if (max_pending_send_size_ != 0 &&
            ctx_ptr->files->waiting_answer_size > MAX_FILE_ANSWER_SIZE &&
            ctx_ptr->pending_send_size > max_pending_send_size_ + MAX_FILE_ANSWER_SIZE) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE,
                           "send error [the peer offers files, but does not receive the answers]");
            return false;
        }
        // The collected packets must be sent before.
        return FlushSendBatch(ctx_ptr) &&
               (ctx_ptr->tls != nullptr ? EncryptAndSend(ctx_ptr, frames.data(), frames.size()) :
                                          SendBatch(ctx_ptr, frames.data(), frames.size()));
    }

    //-------------------------------------------------------------------------
    // An invalid datagram is dropped, it must not affect the others.
    // UDP only. bytes_transferred bytes were received into the receive buffer.
    bool RecvfromData(size_t /*worker_id*/, Context* ctx_ptr, DWORD bytes_transferred) {
        if (bytes_transferred < ASOCK_HEADER_SIZE) {
            ReportWarning(ASOCK_WHERE, "invalid datagram received (too short)", ctx_ptr);
            ctx_ptr->GetBuffer()->ReSet();
            return true; // drop it
        }
        ctx_ptr->GetBuffer()->IncreaseData(bytes_transferred);
        //ASOCK_DBG_LOG(asock::GetSockUsageName(sock_usage_) << ": worker="<< worker_id 
        //  <<",sock="<<ctx_ptr->socket
        //  <<",GetCumulatedLen = " << ctx_ptr->GetBuffer()->GetCumulatedLen() 
        //  << ",recv_ref_cnt=" << ctx_ptr->recv_ref_cnt 
        //  << ",bytes_transferred=" << bytes_transferred
        //);
        char* complete_packet_data = new (std::nothrow) char[bytes_transferred]; //XXX TODO !!!
        if (complete_packet_data == nullptr) {
            ReportError(ASOCK_WHERE, "mem alloc failed", ctx_ptr);
            ctx_ptr->GetBuffer()->ReSet();
            return true; // drop it
        }
        if (cumbuffer::OP_RSLT_OK != ctx_ptr->per_recv_io_ctx->cum_buffer.
            GetData(bytes_transferred, complete_packet_data)) {
            //error !
            ReportError(ASOCK_WHERE, ctx_ptr->per_recv_io_ctx->cum_buffer.GetErrMsg(), ctx_ptr);
            //ctx_ptr->per_recv_io_ctx->is_packet_len_calculated = false;
            delete[] complete_packet_data; //XXX
            ASOCK_DBG_ELOG("error! ");
            //exit(1);
            return false;
        }
        //XXX UDP 이므로 받는 버퍼를 초기화해서, linear free space를 초기화 상태로 
        ctx_ptr->GetBuffer()->ReSet(); //this is udp. all data has arrived!
        //ASOCK_DBG_LOG("worker=" << worker_id << ",sock=" << ctx_ptr->sock_id_copy 
        //  << ",recv_ref_cnt=" << ctx_ptr->recv_ref_cnt 
        //  << ":got complete data [" << complete_packet_data << "]");

        const size_t data_len = ParseHeader(complete_packet_data);
        if(data_len != (size_t)bytes_transferred - ASOCK_HEADER_SIZE) {
            ReportWarning(ASOCK_WHERE, "invalid datagram received (malformed or truncated)",
                          ctx_ptr);
            delete[] complete_packet_data;
            return true; // drop it
        }

        if (cb_on_recved_complete_packet_ != nullptr) {
            //invoke user specific callback
            cb_on_recved_complete_packet_(ctx_ptr, complete_packet_data+ASOCK_HEADER_SIZE, 
                                          bytes_transferred - ASOCK_HEADER_SIZE ); //udp
        } else {
            //invoke user specific implementation
            OnRecvedCompleteData(ctx_ptr, complete_packet_data+ASOCK_HEADER_SIZE, 
                                 bytes_transferred-ASOCK_HEADER_SIZE); //udp
        }
        delete[] complete_packet_data; //XXX
        return true;
    }

    //-----------------------------------------------------
    // Reads the header at the front of the receive buffer. The buffer is enlarged if the packet
    // does not fit.
    // returns the length of the packet with the header, MORE_TO_COME if the header is incomplete,
    // or INVALID_PACKET_LEN if the packet is too large or there is not enough memory.
    size_t  OnCalculateDataLen(Context* ctx_ptr) {
        //ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket <<
        //  " / capacity : " << ctx_ptr->GetBuffer()->GetCapacity() <<
        //  " / total free : " << ctx_ptr->GetBuffer()->GetTotalFreeSpace() <<
        //  " / linear free : " << ctx_ptr->GetBuffer()->GetLinearFreeSpace() <<
        //  " / cumulated : " << ctx_ptr->GetBuffer()->GetCumulatedLen());

        if (ctx_ptr->GetBuffer()->GetCumulatedLen() < (int)ASOCK_HEADER_SIZE) {
            ASOCK_DBG_LOG("more to come");
            return asock::MORE_TO_COME; //more to come 
        }
        ST_HEADER header;
        ctx_ptr->GetBuffer()->PeekData(ASOCK_HEADER_SIZE, header.data_len);
        size_t data_len = ParseHeader(header.data_len);
        if(IsFileFrame(data_len)) {
            data_len = GetFileFrameLen(data_len);
            if(data_len > MAX_FILE_FRAME_LEN) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE, "invalid file frame received");
                return INVALID_PACKET_LEN;
            }
        } else if(data_len > max_packet_len_) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, "invalid packet header received");
            return INVALID_PACKET_LEN;
        }
        size_t supposed_total_len = data_len + ASOCK_HEADER_SIZE;
        if (supposed_total_len > ctx_ptr->GetBuffer()->GetCapacity()) {
            //ASOCK_DBG_RED_LOG("(usg:" << this->sock_usage_ << ")sock:" 
            //  << ctx_ptr->socket << " / packet length : " << supposed_total_len 
            //  << " / buffer is insufficient => increase buffer");
            
            // If the size of the data to be received is larger than the buffer, 
            // increase the buffer capacity. This applies to this connection only.
            size_t new_buffer_len= supposed_total_len * 2;
            if(!ctx_ptr->GetBuffer()->IncreaseBufferAndCopyExisting(new_buffer_len)){
                SetCloseReason(ctx_ptr, ASOCK_WHERE, ctx_ptr->GetBuffer()->GetErrMsg(),
                               EnumErrorLevel::LEVEL_ERROR);
                return INVALID_PACKET_LEN;
            }

            //ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket <<
            //  " / capacity : " << ctx_ptr->GetBuffer()->GetCapacity() <<
            //  " / total free : " << ctx_ptr->GetBuffer()->GetTotalFreeSpace() <<
            //  " / linear free : " << ctx_ptr->GetBuffer()->GetLinearFreeSpace() <<
            //  " / cumulated : " << ctx_ptr->GetBuffer()->GetCumulatedLen());
        };
        ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket <<
                " / packet length : " << supposed_total_len);
        return supposed_total_len;
    }

    /// @endcond
    /// Inheritance usage : override this to get the received packets.
    /// Invoked once for every complete packet, in the order the peer sent them.
    /// Parameters : the connection, the data, and its length (without the header).
    /// See also SetPacketDelimiter() and SetPacketLengthField().
    /// The data is valid only until this returns : copy it if you need it later.
    /// Do not wait here : other clients of the same thread are not handled meanwhile.
    /// @return ignored. To close the connection, use DisconnectById() (server) or
    ///         Disconnect() (client).
    virtual bool OnRecvedCompleteData(Context* ,const char* const, size_t) {
        ReportNotImplemented(ASOCK_WHERE, "OnRecvedCompleteData");
        return false;
    }

    /// Inheritance usage : override this to go on sending after a packet was refused.
    /// TCP, TLS, IPC only. SendData(), SendDataById() or SendToServer() has returned false because
    /// too much data was waiting, and now there is room again : not more than half of the limit
    /// is waiting, see SetMaxPendingSendSize(). Invoked once, until a packet is refused again.
    /// If a large packet is refused although less than half was waiting, this is invoked when
    /// nothing is waiting any more : then every packet is accepted.
    /// Never invoked at the same time as another callback of this connection, and not after it
    /// was closed. If you send from your own thread, it may be invoked before the function that
    /// refused the packet has returned there.
    virtual void OnSendReady(Context*) {}

    /// Inheritance usage : override this to get the received bytes, for SetRawMode(true).
    /// TCP, TLS, IPC only. Parameters : the connection, all bytes that are not used yet, and their
    /// length (at least 1). The data is valid only until this returns.
    /// Do not wait here : other clients of the same thread are not handled meanwhile.
    /// @return How many bytes you have used. The rest stays in the buffer.
    ///  - 0 : the message is not complete yet. This is invoked again when more data has arrived,
    ///    with the same bytes in front.
    ///  - otherwise : this is invoked again at once if there is a rest. So use one message, and
    ///    return its length.
    /// If SetMaxPacketLen() bytes or more are left, the connection is closed : use large data
    /// piece by piece. It is also closed if you return more than len.
    virtual size_t OnRecvedRawData(Context*, const char* const, size_t len) {
        ReportNotImplemented(ASOCK_WHERE, "OnRecvedRawData");
        return len;
    }

protected :
    /// @cond INTERNAL
    // Not used : ASockServerBase and ASockClientBase have members with the same names.
    std::string  server_ip_ ;
    std::string  server_ipc_socket_path_ = "";
    int server_port_ {-1};
    /// @endcond
};
} //namaspace
#endif
