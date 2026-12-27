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

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace asock {
// The biggest value that SetMaxPacketLen() accepts. It fits into the 4 byte header.
const size_t MAX_PROTOCOL_DATA_LEN  = 999999999;
// Packets larger than this are refused, see SetMaxPacketLen().
const size_t DEFAULT_MAX_PACKET_LEN = 64 * 1024 * 1024;
const size_t INVALID_PACKET_LEN     = static_cast<size_t>(-1);

// The last error message is written by several threads.
class LastErrMsg {
public :
    LastErrMsg& operator=(const std::string& msg) {
        std::lock_guard<std::mutex> lock(lock_);
        msg_ = msg;
        return *this;
    }
    operator std::string() const {
        std::lock_guard<std::mutex> lock(lock_);
        return msg_;
    }
private :
    mutable std::mutex lock_;
    std::string msg_;
};
inline std::ostream& operator<<(std::ostream& os, const LastErrMsg& msg) {
    return os << static_cast<std::string>(msg);
}

////////////////////////////////////////////////////////////////////////////////
class ASockWinBase {
public :
    virtual ~ASockWinBase() {};
    virtual void SetUsage()=0;
    //-------------------------------------------------------------------------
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
    bool SetBufferCapacity(size_t max_data_len) {
        if(max_data_len<=0) {
            err_msg_ = " length is invalid";
            return false;
        }
        // The buffer must be able to hold at least one header.
        max_data_len_ = max_data_len < HEADER_SIZE ? HEADER_SIZE : max_data_len;
        return true;
    }
    //-------------------------------------------------------------------------
    // Upper limit of the user data length of one packet, for send and receive.
    // A peer announcing a larger packet is disconnected.
    // Call this before running the server / connecting the client.
    bool SetMaxPacketLen(size_t max_packet_len) {
        if(max_packet_len == 0 || max_packet_len > MAX_PROTOCOL_DATA_LEN) {
            err_msg_ = "max packet length is invalid";
            return false;
        }
        max_packet_len_ = max_packet_len;
        return true;
    }
    //-------------------------------------------------------------------------
    // Upper limit of the memory for data that waits to be sent, for each connection.
    // Data waits if the peer receives more slowly than you send.
    // If a packet does not fit, SendData(), SendDataById() and SendToServer() return
    // false and nothing of this packet is sent. The connection stays open : try again
    // later, drop the packet or close the connection.
    // If nothing is waiting, a packet is always accepted, even if it is larger.
    // 0 : no limit. The memory grows as long as the peer does not receive.
    // Call this before running the server / connecting the client.
    void SetMaxPendingSendSize(size_t max_pending_send_size) {
        max_pending_send_size_ = max_pending_send_size;
    }
    //-------------------------------------------------------------------------
    // Collects the packets sent within the receive callback, and sends them at once.
    // TCP, IPC only. Off by default.
    // Turn it on only if all of these are true :
    //  - you answer within the receive callback, on the same connection
    //  - the peer sends many small packets without waiting for each answer
    //    (so one recv can return several packets at once),
    //    or you send several small packets within one callback
    //  - the callback is short, and does not wait for anything (especially the peer)
    // The collected packets are sent as soon as your callback has returned for every
    // packet that arrived together (in one recv). ASock does not wait for more packets
    // to arrive, and it does not wait until 64KB are collected.
    // They are sent before that if the next packet would make the collected data larger
    // than 64KB (MAX_SEND_BATCH_LEN, including the headers).
    // A packet larger than 64KB is not collected, it is sent immediately.
    // Packets sent by other threads or outside of the callback are sent immediately.
    // The order of the packets does not change.
    // SendData() returns true for a collected packet. If sending fails later, the
    // connection is closed and the disconnected callback is invoked.
    // Call this before running the server / connecting the client.
    void SetSendBatching(bool is_use) {
        is_send_batching_ = is_use;
    }
    //-------------------------------------------------------------------------
    std::string GetLastErrMsg(){
        return err_msg_; 
    }
    //-------------------------------------------------------------------------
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
    HANDLE  handle_completion_port_ {NULL};

protected :
    size_t  max_data_len_ {0};
    size_t  max_packet_len_ {DEFAULT_MAX_PACKET_LEN};
    size_t  max_pending_send_size_ {DEFAULT_MAX_PENDING_SEND_SIZE};
    bool    is_send_batching_ {false};
    bool    is_winsock_init_ {false};
    LastErrMsg  err_msg_ ;
    ENUM_SOCK_USAGE sock_usage_ {asock::SOCK_USAGE_UNKNOWN};
    std::function<bool(Context*,const char* const,size_t)>cb_on_recved_complete_packet_{nullptr};
    Context* udp_server_ctx_ptr = nullptr;

    //-------------------------------------------------------------------------
    //for udp server, client only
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
        DBG_LOG("curr SO_MAX_MSG_SIZE = " << opt_cur_max_msg_size );
        DBG_LOG("max_data_len_ = " << max_data_len_ );
        DBG_LOG("max val = " << opt_val );
        //--------------
        if (getsockopt(socket, SOL_SOCKET, SO_SNDBUF, (char*) &opt_cur, 
                       (SOCKLEN_T*)&opt_len) == -1) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        DBG_LOG("curr SO_SNDBUF = " << opt_cur );
        if (opt_val > opt_cur) {
            if (setsockopt(socket, SOL_SOCKET, SO_SNDBUF, (char*)&opt_val, 
                           sizeof(opt_val)) == -1) {
            BuildErrMsgString(WSAGetLastError());
                return false;
            }
            DBG_LOG("set SO_SNDBUF = " << opt_val );
        }
        //--------------
        if (getsockopt(socket, SOL_SOCKET, SO_RCVBUF, (char*) & opt_cur, 
                       (SOCKLEN_T*)&opt_len) == -1) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        DBG_LOG("curr SO_RCVBUF = " << opt_cur);
        if (opt_val > opt_cur) {
            if (setsockopt(socket, SOL_SOCKET, SO_RCVBUF, (char*)&opt_val, 
                           sizeof(opt_val)) == -1) {
            BuildErrMsgString(WSAGetLastError());
                return false;
            }
            DBG_LOG("set SO_RCVBUF = " << opt_val );
        }
        return true;
    }

    //-------------------------------------------------------------------------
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
    void ReleaseWinsock() {
        if (is_winsock_init_) {
            WSACleanup();
            is_winsock_init_ = false;
        }
    }

    //-------------------------------------------------------------------------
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
        ELOG(msg);
    }

    //-------------------------------------------------------------------------
    bool IsValidSendLen(const char* data_ptr, size_t len) {
        if(len > max_packet_len_ || (data_ptr == nullptr && len > 0)) {
            err_msg_ = "send error [invalid data or length : " + std::to_string(len) + "]";
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // Overridden by the TLS classes.
    // Prepares the certificates. No other thread is running.
    virtual bool InitTls() {
        return true;
    }
    // tls stays nullptr without TLS. Called by several threads at once.
    virtual bool CreateTlsSession(std::unique_ptr<TlsSession>* /*tls*/) {
        return true;
    }
    // Server only. ctx_lock is not held.
    virtual void OnTlsHandshakeCompleted(Context* /*ctx_ptr*/) {}

    //-------------------------------------------------------------------------
    // TLS only. ctx_lock must be held. Sends what the session has for the peer.
    // returns false if the connection is broken
    bool SendEncrypted(Context* ctx_ptr) {
        std::vector<char> encrypted;
        if (!ctx_ptr->tls->TakeEncrypted(&encrypted)) {
            err_msg_ = ctx_ptr->tls->GetErrMsg();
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
            err_msg_ = ctx_ptr->tls->GetErrMsg();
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
                DBG_LOG("close_notify was not sent");
            }
        }
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. Must be checked before a packet is accepted.
    bool IsPendingSendFull(Context* ctx_ptr, size_t len) {
        const size_t pending_size = ctx_ptr->pending_send_size;
        if (max_pending_send_size_ == 0 || pending_size == 0) {
            return false;
        }
        // The collected packets were already accepted, they will be waiting too.
        const size_t batch_len = ctx_ptr->send_batch ? ctx_ptr->send_batch->size() : 0;
        if (pending_size + batch_len + HEADER_SIZE + len + PENDING_SEND_ITEM_SIZE <=
            max_pending_send_size_) {
            return false;
        }
        err_msg_ = "send error [too much data is waiting to be sent]";
        return true;
    }

    //-------------------------------------------------------------------------
    static void ClearPendingSend(Context* ctx_ptr) {
        while(!ctx_ptr->pending_send_deque.empty() ) {
            delete [] ctx_ptr->pending_send_deque.front().pending_sent_data;
            ctx_ptr->pending_send_deque.pop_front();
        }
        ctx_ptr->is_sent_pending = false;
        ctx_ptr->pending_send_size = 0;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. If this fails, the connection must be shut down.
    virtual bool SendBatch(Context* ctx_ptr, const char* data, size_t len) = 0;

    //-------------------------------------------------------------------------
    // Collects the packets that are sent while this object exists.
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
    bool AddToSendBatch(Context* ctx_ptr, const ST_HEADER& header,
                        const char* data_ptr, size_t len, bool* is_batched) {
        *is_batched = false;
        std::vector<char>* batch = ctx_ptr->send_batch;
        if (batch == nullptr) {
            return true;
        }
        const size_t total_len = HEADER_SIZE + len;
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
        batch->insert(batch->end(), header.data_len, header.data_len + HEADER_SIZE);
        if (len > 0) {
            batch->insert(batch->end(), data_ptr, data_ptr + len);
        }
        *is_batched = true;
        return true;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // returns false if the connection is broken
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
    // ctx_lock must be held. TCP, IPC only, and no former send may be outstanding.
    // Sends the header and the data without copying them into one buffer.
    // The socket is non-blocking : this never waits.
    // returns the number of bytes sent. The caller must send the rest.
    static size_t TrySendNow(SOCKET_T sock, ST_HEADER& header, const char* data_ptr, size_t len) {
        WSABUF parts[2];
        parts[0].buf = header.data_len;
        parts[0].len = (ULONG)HEADER_SIZE;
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
                err_msg_ = ctx_ptr->tls->GetErrMsg();
                return false;
            }
            if (ctx_ptr->is_tls_handshaking) {
                const EnumTlsResult result = ctx_ptr->tls->Handshake();
                // If it failed, this tells the peer why.
                if (!SendEncrypted(ctx_ptr) || !ctx_ptr->is_connected) {
                    return false;
                }
                if (result == EnumTlsResult::TLS_NEED_MORE) {
                    return true;
                }
                if (result != EnumTlsResult::TLS_OK) {
                    err_msg_ = ctx_ptr->tls->GetErrMsg();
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
            if (!ctx_ptr->is_connected) {
                return true; // Disconnect() was called in the callback
            }
            CumBuffer* buffer = ctx_ptr->GetBuffer();
            if (buffer->GetCumulatedLen() == 0) {
                buffer->ReSet();
            }
            if (buffer->GetLinearFreeSpace() == 0) {
                err_msg_ = "no linear free space left";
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
                    err_msg_ = ctx_ptr->tls->GetErrMsg();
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
    bool RecvData(size_t /*worker_id*/, Context* ctx_ptr, DWORD bytes_transferred) {
        if (ctx_ptr->is_disconnect_requested) {
            return false; // DisconnectById() was called
        }
        if (ctx_ptr->tls != nullptr) {
            return HandleEncryptedData(ctx_ptr, ctx_ptr->tls_recv_buffer.data(), bytes_transferred);
        }
        //DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket <<
		//  " / capacity : " << ctx_ptr->GetBuffer()->GetCapacity() <<
		//  " / total free : " << ctx_ptr->GetBuffer()->GetTotalFreeSpace() <<
		//  " / linear free : " << ctx_ptr->GetBuffer()->GetLinearFreeSpace() <<
		//  " / cumulated : " << ctx_ptr->GetBuffer()->GetCumulatedLen());

        ctx_ptr->GetBuffer()->IncreaseData(bytes_transferred);
        return HandleRecvedPackets(ctx_ptr);
    }

    //-------------------------------------------------------------------------
    // Invokes the callback for every complete packet in the receive buffer.
    // returns false if this connection must be closed
    bool HandleRecvedPackets(Context* ctx_ptr) {
        SendBatchScope send_batch_scope(this, ctx_ptr);
        CallbackScope callback_scope(ctx_ptr);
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
                //LOG("got complete packet:" << packet_len - HEADER_SIZE);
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
                        err_msg_ = "mem alloc failed";
                        ELOG(err_msg_);
                        return false;
                    }
                    if (cumbuffer::OP_RSLT_OK !=
                        ctx_ptr->per_recv_io_ctx->cum_buffer.GetData(
                            packet_len, copied_packet.get())) {
                        //error !
                        err_msg_ = ctx_ptr->per_recv_io_ctx->cum_buffer.GetErrMsg();
                        ELOG(err_msg_);
                        ctx_ptr->per_recv_io_ctx->is_packet_len_calculated = false;
                        return false;
                    }
                    complete_packet_data = copied_packet.get();
                }
                if (cb_on_recved_complete_packet_ != nullptr) {
                    //invoke user specific callback
                    cb_on_recved_complete_packet_(ctx_ptr, 
                                                  complete_packet_data+HEADER_SIZE , 
                                                  ctx_ptr->per_recv_io_ctx->complete_recv_len-HEADER_SIZE);
                } else {
                    //invoke user specific implementation
                    OnRecvedCompleteData(ctx_ptr, complete_packet_data+HEADER_SIZE, 
                                         ctx_ptr->per_recv_io_ctx->complete_recv_len-HEADER_SIZE);
                }
                ctx_ptr->per_recv_io_ctx->is_packet_len_calculated = false;
                if (ctx_ptr->is_disconnect_requested) {
                    return false; // DisconnectById() was called
                }
                if (!ctx_ptr->is_connected) {
                    return true; // Disconnect() was called in the callback
                }
            }
        } //while
        return true;
    }

    //-------------------------------------------------------------------------
    // An invalid datagram is dropped, it must not affect the others.
    bool RecvfromData(size_t /*worker_id*/, Context* ctx_ptr, DWORD bytes_transferred) {
        if (bytes_transferred < HEADER_SIZE) {
            err_msg_ = "invalid datagram received (too short)";
            ctx_ptr->GetBuffer()->ReSet();
            return true; // drop it
        }
        ctx_ptr->GetBuffer()->IncreaseData(bytes_transferred);
        //DBG_LOG(asock::GetSockUsageName(sock_usage_) << ": worker="<< worker_id 
        //  <<",sock="<<ctx_ptr->socket
        //  <<",GetCumulatedLen = " << ctx_ptr->GetBuffer()->GetCumulatedLen() 
        //  << ",recv_ref_cnt=" << ctx_ptr->recv_ref_cnt 
        //  << ",bytes_transferred=" << bytes_transferred
        //);
        char* complete_packet_data = new (std::nothrow) char[bytes_transferred]; //XXX TODO !!!
        if (complete_packet_data == nullptr) {
            err_msg_ = "mem alloc failed";
            ELOG(err_msg_);
            ctx_ptr->GetBuffer()->ReSet();
            return true; // drop it
        }
        if (cumbuffer::OP_RSLT_OK != ctx_ptr->per_recv_io_ctx->cum_buffer.
            GetData(bytes_transferred, complete_packet_data)) {
            //error !
            err_msg_ = ctx_ptr->per_recv_io_ctx->cum_buffer.GetErrMsg();
            //ctx_ptr->per_recv_io_ctx->is_packet_len_calculated = false;
            delete[] complete_packet_data; //XXX
            DBG_ELOG("error! ");
            //exit(1);
            return false;
        }
        //XXX UDP 이므로 받는 버퍼를 초기화해서, linear free space를 초기화 상태로 
        ctx_ptr->GetBuffer()->ReSet(); //this is udp. all data has arrived!
        //DBG_LOG("worker=" << worker_id << ",sock=" << ctx_ptr->sock_id_copy 
        //  << ",recv_ref_cnt=" << ctx_ptr->recv_ref_cnt 
        //  << ":got complete data [" << complete_packet_data << "]");

        const size_t data_len = ParseHeader(complete_packet_data);
        if(data_len != (size_t)bytes_transferred - HEADER_SIZE) {
            err_msg_ = "invalid datagram received (malformed or truncated)";
            ELOG(err_msg_);
            delete[] complete_packet_data;
            return true; // drop it
        }

        if (cb_on_recved_complete_packet_ != nullptr) {
            //invoke user specific callback
            cb_on_recved_complete_packet_(ctx_ptr, complete_packet_data+HEADER_SIZE, 
                                          bytes_transferred - HEADER_SIZE ); //udp
        } else {
            //invoke user specific implementation
            OnRecvedCompleteData(ctx_ptr, complete_packet_data+HEADER_SIZE, 
                                 bytes_transferred-HEADER_SIZE); //udp
        }
        delete[] complete_packet_data; //XXX
        return true;
    }

    //-----------------------------------------------------
    size_t  OnCalculateDataLen(Context* ctx_ptr) {
        //DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket <<
        //  " / capacity : " << ctx_ptr->GetBuffer()->GetCapacity() <<
        //  " / total free : " << ctx_ptr->GetBuffer()->GetTotalFreeSpace() <<
        //  " / linear free : " << ctx_ptr->GetBuffer()->GetLinearFreeSpace() <<
        //  " / cumulated : " << ctx_ptr->GetBuffer()->GetCumulatedLen());

        if (ctx_ptr->GetBuffer()->GetCumulatedLen() < (int)HEADER_SIZE) {
            DBG_LOG("more to come");
            return asock::MORE_TO_COME; //more to come 
        }
        ST_HEADER header;
        ctx_ptr->GetBuffer()->PeekData(HEADER_SIZE, header.data_len);
        const size_t data_len = ParseHeader(header.data_len);
        if(data_len > max_packet_len_) {
            err_msg_ = "invalid packet header received";
            return INVALID_PACKET_LEN;
        }
        size_t supposed_total_len = data_len + HEADER_SIZE;
        if (supposed_total_len > ctx_ptr->GetBuffer()->GetCapacity()) {
            //DBG_RED_LOG("(usg:" << this->sock_usage_ << ")sock:" 
            //  << ctx_ptr->socket << " / packet length : " << supposed_total_len 
            //  << " / buffer is insufficient => increase buffer");
            
            // If the size of the data to be received is larger than the buffer, 
            // increase the buffer capacity. This applies to this connection only.
            size_t new_buffer_len= supposed_total_len * 2;
            if(!ctx_ptr->GetBuffer()->IncreaseBufferAndCopyExisting(new_buffer_len)){
                err_msg_ = ctx_ptr->GetBuffer()->GetErrMsg();
                return INVALID_PACKET_LEN;
            }

            //DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket <<
            //  " / capacity : " << ctx_ptr->GetBuffer()->GetCapacity() <<
            //  " / total free : " << ctx_ptr->GetBuffer()->GetTotalFreeSpace() <<
            //  " / linear free : " << ctx_ptr->GetBuffer()->GetLinearFreeSpace() <<
            //  " / cumulated : " << ctx_ptr->GetBuffer()->GetCumulatedLen());
        };
        DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket <<
                " / packet length : " << supposed_total_len);
        return supposed_total_len;
    }

    virtual bool OnRecvedCompleteData(Context* ,const char* const, size_t) {
        PrintErrMsg("ERROR! OnRecvedCompleteData not implemented!\n");
        return false;
    }

protected :
    std::string  server_ip_ ;
    std::string  server_ipc_socket_path_ = "";
    int server_port_ {-1};
};
} //namaspace
#endif
