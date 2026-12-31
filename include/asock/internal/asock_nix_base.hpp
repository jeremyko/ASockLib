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

#ifndef ASOCKNIXBASE_HPP
#define ASOCKNIXBASE_HPP

#include <atomic>
#include <queue>
#include <cassert>
#include <cstdlib>
#include <string>
#include <functional>
#include <memory>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <poll.h>
#include <cstdio>
#include <unordered_map>
#include "asock_comm.hpp"
#include "asock_error.hpp"
#include "asock_file.hpp"
#include "asock_address.hpp"
#include "asock_socket_option.hpp"

////////////////////////////////////////////////////////////////////////////////
namespace asock {

/// @cond INTERNAL
// macOS has no MSG_NOSIGNAL : SO_NOSIGPIPE is set on the socket instead.
#ifdef MSG_NOSIGNAL
const int SEND_FLAGS = MSG_NOSIGNAL;
#else
const int SEND_FLAGS = 0;
#endif
/// @endcond
/// The biggest value that SetMaxPacketLen() accepts. It fits into the 4 byte header.
const size_t MAX_PROTOCOL_DATA_LEN  = 999999999;
/// Packets larger than this are refused, see SetMaxPacketLen().
const size_t DEFAULT_MAX_PACKET_LEN = 64 * 1024 * 1024;
/// @cond INTERNAL
// OnCalculateDataLen() returns this if the connection must be closed.
const size_t INVALID_PACKET_LEN     = static_cast<size_t>(-1);

/// @endcond
/// The functions that all servers and clients have.
class ASockNixBase : public ASockFileBase, public ASockOptionBase {
public :
    /// @cond INTERNAL
    virtual ~ASockNixBase() {};

    // Sets sock_usage_. The public classes override it.
    virtual void SetUsage()=0;
    //-------------------------------------------------------------------------
    // No function of the socket waits from now on.
    bool SetSocketNonBlocking(int sock_fd) {
        int oldflags  ;
        if ((oldflags = fcntl( sock_fd,F_GETFL, 0)) < 0 ) {
            err_msg_ = "fcntl F_GETFL error [" + std::string(strerror(errno))+ "]";
            return  false;
        }
        int ret  = fcntl( sock_fd,F_SETFL,oldflags | O_NONBLOCK) ;
        if ( ret < 0 ) {
            err_msg_ = "fcntl O_NONBLOCK error [" + std::string(strerror(errno))+ "]";
            return  false;
        }
        return true;
    }
    /// @endcond

    //-------------------------------------------------------------------------
    /// Sends one packet to the peer whose callback is running.
    /// Use this within the callbacks of the same connection. A server uses a Context
    /// again for a new client after the connection is closed. To send later or from
    /// another thread, keep ctx_ptr->connection_id and use SendDataById() of the server.
    /// Does not wait : what the system can not take now is sent later, in the same order.
    /// @param ctx_ptr   the Context that the callback was given
    /// @param data_ptr  your data, it is copied if necessary
    /// @param len       length of your data, without the header
    /// @return false if the connection is closed, if the packet is larger than
    ///         SetMaxPacketLen(), or if too much data is waiting (see SetMaxPendingSendSize()).
    ///         true does not mean that the peer received it.
    bool SendData(Context* ctx_ptr, const char* data_ptr, size_t len) {
        if(sock_usage_ == SOCK_USAGE_TCP_SERVER || sock_usage_ == SOCK_USAGE_IPC_SERVER) {
            if(send_data_checker_.IsWarningNecessary(ctx_ptr)) {
                ReportError(ASOCK_WHERE, SEND_DATA_WARNING);
            }
        }
        std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
        return SendDataLocked(ctx_ptr, data_ptr, len);
    }

    //-------------------------------------------------------------------------
    /// @cond INTERNAL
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

    //-----------------------------------------------------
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
    bool SetCbOnRecvedCompletePacket(std::function<bool(Context*,const char* const,size_t)> cb ) {
        //for composition usage
        if(cb != nullptr) {
            cb_on_recved_complete_packet_ = cb;
        } else {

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

private:
    /// @cond INTERNAL
    //size_t            max_event_  {0};
    // Contexts of closed connections. They are used again for new clients (server only).
    std::queue<Context*> queue_ctx_cache_;
    std::mutex           ctx_cache_lock_ ; // for queue_ctx_cache_
    SendDataChecker      send_data_checker_; // server only
    // nullptr : OnRecvedCompleteData() is invoked instead.
    std::function<bool(Context*,const char* const,size_t)> cb_on_recved_complete_packet_{nullptr};
    // nullptr : OnSendReady() is invoked instead.
    std::function<void(Context*)> cb_on_send_ready_ {nullptr};
    // nullptr : OnRecvedRawData() is invoked instead.
    std::function<size_t(Context*,const char* const,size_t)> cb_on_recved_raw_data_ {nullptr};

    //-------------------------------------------------------------------------
    // SetRawMode(true) : the packets have no header.
    size_t GetHeaderLen() const {
        return is_raw_mode_ ? 0 : ASOCK_HEADER_SIZE;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held.
    // Sends the header and the data without copying them into one buffer.
    // err : 0, or errno after sending
    // returns the number of bytes sent. The caller must send the rest. UDP : all or nothing.
    size_t TrySendNow(Context* ctx_ptr, ST_HEADER& header, const char* data_ptr, size_t len,
                      int* err) {
        *err = 0;
        if(ctx_ptr->is_sent_pending || // keep the order
           ctx_ptr->tls != nullptr) { // must be encrypted first
            return 0;
        }
        struct iovec parts[2];
        parts[0].iov_base = header.data_len;
        parts[0].iov_len  = GetHeaderLen();
        parts[1].iov_base = const_cast<char*>(data_ptr); // it is not modified
        parts[1].iov_len  = len;
        struct msghdr msg;
        memset(&msg, 0x00, sizeof(msg));
        msg.msg_iov    = parts;
        msg.msg_iovlen = (len > 0) ? 2 : 1;
        if(sock_usage_ == SOCK_USAGE_UDP_SERVER) { // client : already set! (via connect)
            msg.msg_name    = &ctx_ptr->client_addr;
            msg.msg_namelen = ctx_ptr->client_addr.GetLen();
        }
        const ssize_t sent_len = sendmsg(ctx_ptr->socket, &msg, SEND_FLAGS);
        if(sent_len < 0) {
            *err = errno;
            if(sock_usage_ != SOCK_USAGE_UDP_SERVER && sock_usage_ != SOCK_USAGE_UDP_CLIENT) {
                KeepSendError(ctx_ptr, *err); // the next call would report another one
            }
        }
        return (sent_len > 0) ? (size_t)sent_len : 0;
    }

    //-------------------------------------------------------------------------
    // The peer has closed the connection, or this side did : the disconnected callback tells it.
    // errno has other values if there is a real problem, for example with the network.
    static bool IsClosedByPeer(int err) {
        return err == ECONNRESET || err == EPIPE || err == ECONNABORTED || err == ENOTCONN ||
               err == EPROTOTYPE; // macOS : the peer is just closing it
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. TCP, IPC only. err : errno after sending
    // Is the connection broken? The system tells the reason only once.
    void KeepSendError(Context* ctx_ptr, int err) {
        if(err != EWOULDBLOCK && err != EAGAIN && err != EINTR && err != ENOBUFS &&
           err != ENOMEM && !IsClosedByPeer(err)) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE,
                           "send error [" + std::string(strerror(err)) + "]");
        }
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. Sends now, or later if the socket buffer is full.
    // data_buffer : with the header. It is copied if it must wait.
    // returns false if it failed, err_msg_ is set.
    bool SendBuffer(Context* ctx_ptr, const char* data_buffer, size_t total_len) {
        //if sent is pending, just push to queue. 
        if(ctx_ptr->is_sent_pending){  
            PENDING_SENT pending_sent;
            pending_sent.pending_sent_data = new char[total_len];
            pending_sent.pending_sent_len  = total_len;
            memcpy(pending_sent.pending_sent_data, data_buffer, total_len);
            if(sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
                //udp(server) : the queue keeps the remote address of the client with the data
                memcpy( &pending_sent.udp_remote_addr, 
                        &ctx_ptr->client_addr,
                          sizeof(pending_sent.udp_remote_addr));
            }
            ctx_ptr->pending_send_deque.push_back(pending_sent);
#ifdef __APPLE__
            if(!ControlKq(ctx_ptr, EVFILT_WRITE, EV_ADD|EV_ENABLE )) {
#elif __linux__
            // SendData
            if(!ControlEpoll (ctx_ptr, EPOLLIN | EPOLLOUT , EPOLL_CTL_MOD)){
#endif
                delete [] pending_sent.pending_sent_data ;
                ctx_ptr->pending_send_deque.pop_back();
                return false;
            }
            ctx_ptr->pending_send_size += total_len + PENDING_SEND_ITEM_SIZE;
            return true;
        }
        size_t total_sent = 0;
        const char* data_position_ptr = data_buffer;
        while( total_sent < total_len) {
            ssize_t sent_len =0;
            size_t remained_len = total_len-total_sent;
            if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
                //UDP : all or nothing. no partial sent, send with header.
                sent_len = sendto(ctx_ptr->socket,  data_position_ptr, remained_len , SEND_FLAGS,
                                (struct sockaddr*)& ctx_ptr->client_addr,
                                ctx_ptr->client_addr.GetLen()) ;
            } else if ( sock_usage_ == SOCK_USAGE_UDP_CLIENT ) {
                //UDP : all or nothing. no partial sent, send with header.
                sent_len = sendto(ctx_ptr->socket,  data_position_ptr, remained_len , SEND_FLAGS,
                                0, 0) ; //client : already set! (via connect)
            } else {
                sent_len = send(ctx_ptr->socket, data_position_ptr, remained_len, SEND_FLAGS);
            }

            if(sent_len > 0) {
                total_sent += sent_len ;
                data_position_ptr += sent_len ;
            } else if( sent_len < 0 ) {
                if ( errno == EWOULDBLOCK || errno == EAGAIN ) {
                    //send later
                    PENDING_SENT pending_sent;
                    pending_sent.pending_sent_data = new char [remained_len]; 
                    pending_sent.pending_sent_len  = remained_len;
                    memcpy(pending_sent.pending_sent_data,data_position_ptr,remained_len);
                    if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
                        //udp(server) : the queue keeps the remote address of the client with the data
                        memcpy( &pending_sent.udp_remote_addr, 
                                &ctx_ptr->client_addr,
                                  sizeof(pending_sent.udp_remote_addr));
                    }
                    ctx_ptr->pending_send_deque.push_back(pending_sent);
#ifdef __APPLE__
                    if(!ControlKq(ctx_ptr, EVFILT_WRITE, EV_ADD|EV_ENABLE )){
#elif __linux__
                    // SendData
                    if(!ControlEpoll (ctx_ptr, EPOLLIN | EPOLLOUT, EPOLL_CTL_MOD)){
#endif
                        delete [] pending_sent.pending_sent_data;
                        ctx_ptr->pending_send_deque.pop_back();
                        return false;
                    }
                    ctx_ptr->is_sent_pending = true;
                    ctx_ptr->pending_send_size += remained_len + PENDING_SEND_ITEM_SIZE;
                    return true;
                } else if ( errno != EINTR ) {
                    // err_msg_ need lock for multithread
                    const int err = errno;
                    if(sock_usage_ != SOCK_USAGE_UDP_SERVER &&
                       sock_usage_ != SOCK_USAGE_UDP_CLIENT) {
                        KeepSendError(ctx_ptr, err);
                    }
                    err_msg_ = "send error [" + std::string(strerror(err)) + "]";
                    return false;
                }
            }
        }//while
        return true;
    } 

    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // Sends data that can not be refused any more (collected packets, encrypted data) : if it
    // fails, the connection is closed, and this returns false.
    bool SendBatch(Context* ctx_ptr, const char* data, size_t len) {
        if(ctx_ptr->socket < 0) {
            return false;
        }
        if(!SendBuffer(ctx_ptr, data, len)) {
            // The user was already told that these packets are sent : close the
            // connection. It is detected by the next recv.
            shutdown(ctx_ptr->socket, SHUT_RDWR);
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // Collects the packets that are sent while this object exists.
    // Does nothing if SetSendBatching() is off.
    class SendBatchScope {
    public :
        SendBatchScope(ASockNixBase* owner, Context* ctx_ptr)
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
        ASockNixBase* owner_;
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
    // Reads the header at the front of the receive buffer. The buffer is enlarged if the packet
    // does not fit.
    // returns the length of the packet with the header, MORE_TO_COME if the header is incomplete,
    // or INVALID_PACKET_LEN if the packet is too large or there is not enough memory.
    size_t  OnCalculateDataLen(Context* ctx_ptr) {
        // ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket  <<
        //  " / capacity : " << ctx_ptr->recv_buffer.GetCapacity() <<
        //  " / total free : " << ctx_ptr->recv_buffer.GetTotalFreeSpace() <<
        //  " / linear free : " << ctx_ptr->recv_buffer.GetLinearFreeSpace() <<
        //  " / cumulated : " << ctx_ptr->recv_buffer.GetCumulatedLen() );
 
        if( ctx_ptr->recv_buffer.GetCumulatedLen() < (int)ASOCK_HEADER_SIZE ) {
            ASOCK_DBG_LOG("more to come");
            return asock::MORE_TO_COME ; //more to come
        }
        ST_HEADER header ;
        ctx_ptr->recv_buffer.PeekData(ASOCK_HEADER_SIZE, header.data_len);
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
        if(supposed_total_len > ctx_ptr->recv_buffer.GetCapacity()) {
            // ASOCK_DBG_RED_LOG( "(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket  <<
            //  " / packet length : " << supposed_total_len <<
            //  " / buffer is insufficient => increase buffer");

            // If the size of the data to be received is larger than the buffer,
            // increase the buffer capacity.
            // This applies to this connection only.
            size_t new_buffer_len= supposed_total_len * 2;
            if(!ctx_ptr->recv_buffer.IncreaseBufferAndCopyExisting(new_buffer_len)) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE, ctx_ptr->recv_buffer.GetErrMsg(),
                               EnumErrorLevel::LEVEL_ERROR);
                return INVALID_PACKET_LEN;
            }

            // ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket  <<
            //  " / capacity : " << ctx_ptr->recv_buffer.GetCapacity() <<
            //  " / total free : " << ctx_ptr->recv_buffer.GetTotalFreeSpace() <<
            //  " / linear free : " << ctx_ptr->recv_buffer.GetLinearFreeSpace() <<
            //  " / cumulated : " << ctx_ptr->recv_buffer.GetCumulatedLen() );
        }
        // ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket  
        //   << " / packet length : " << supposed_total_len );
        return supposed_total_len ;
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
    virtual bool OnRecvedCompleteData(Context* , const char* const , size_t ) {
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
    // Server only : the connected clients. Needs map_lock_ of the server while it is running.
    std::unordered_map<SOCKET_T, Context*> map_sock_ctx_;
    // TCP, UDP or IPC, server or client. TLS uses the values of TCP.
    ENUM_SOCK_USAGE sock_usage_ {asock::SOCK_USAGE_UNKNOWN};
    // The initial size of the receive buffers, it grows if a packet is larger.
    // UDP : it does not grow, this is the maximum size of a datagram with the header.
    size_t  max_data_len_ {0};
    size_t  max_packet_len_ {DEFAULT_MAX_PACKET_LEN}; // see SetMaxPacketLen()
    bool    is_raw_mode_ {false}; // see SetRawMode()
    // raw mode only : see SetPacketDelimiter(), SetPacketLengthField()
    PacketFormat packet_format_;
    bool    is_websocket_ {false}; // see ASockWebSocketServer, ASockWebSocketClient
    size_t  max_pending_send_size_ {DEFAULT_MAX_PENDING_SEND_SIZE}; // see SetMaxPendingSendSize()
    bool    is_send_batching_ {false}; // see SetSendBatching()
    // client only : for connecting, and the handshake of TLS
    int         connect_timeout_secs_ {10};
    std::atomic<bool> is_server_running_  {false}; // server only

#ifdef __APPLE__
    // client only : one event is enough. The server has one kqueue for each thread, see ServerLoop.
    struct  kevent* kq_events_ptr_ {nullptr};
    int     kq_fd_ {-1};
#elif __linux__
    // client only : one event is enough. The server has one epoll for each thread, see ServerLoop.
    struct  epoll_event* ep_events_{nullptr};
    int     ep_fd_ {-1};
#endif

    //-------------------------------------------------------------------------
    // See ASockErrorBase.
    bool IsServer() const override {
        return sock_usage_ == SOCK_USAGE_TCP_SERVER || sock_usage_ == SOCK_USAGE_UDP_SERVER ||
               sock_usage_ == SOCK_USAGE_IPC_SERVER;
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
            shutdown(ctx_ptr->socket, SHUT_RDWR);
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
            shutdown(ctx_ptr->socket, SHUT_RDWR);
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
            if (send(ctx_ptr->socket, encrypted.data(), encrypted.size(), SEND_FLAGS) < 0) {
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
    // ctx_lock must be held
    void RequestDisconnect(Context* ctx_ptr) {
        FlushSendBatch(ctx_ptr); // the user was already told that these are sent
        CloseTls(ctx_ptr);
        ctx_ptr->is_disconnect_requested = true;
        shutdown(ctx_ptr->socket, SHUT_RDWR); // wakes up the server thread
    }

    //-------------------------------------------------------------------------
    // Server only. ctx_lock must be held, and the connection must be alive.
    // The same, but the data that is waiting is sent before. The thread that handles this client
    // does it, see CloseIfAllSent(). returns false if it failed, err_msg_ is set.
    bool RequestDisconnectAfterSend(Context* ctx_ptr) {
        FlushSendBatch(ctx_ptr); // the user was already told that these are sent
#ifdef __APPLE__
        if(!ControlKq(ctx_ptr, EVFILT_WRITE, EV_ADD|EV_ENABLE )) {
#elif __linux__
        if(!ControlEpoll (ctx_ptr, EPOLLIN | EPOLLOUT , EPOLL_CTL_MOD)){
#endif
            return false;
        }
        ctx_ptr->is_disconnect_after_send = true;
        return true;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // All packets are sent by this function. Adds the header, encrypts it for TLS, and sends it
    // now or later. returns false if the packet is not accepted, err_msg_ is set.
    bool SendDataLocked(Context* ctx_ptr, const char* data_ptr, size_t len) {
        if(len > max_packet_len_ || (data_ptr == nullptr && len > 0)) {
            err_msg_ = "send error [invalid data or length : " + std::to_string(len) + "]";
            return false;
        }
        if(!ctx_ptr->is_connected || ctx_ptr->socket < 0 ||
           ctx_ptr->is_disconnect_requested || ctx_ptr->is_disconnect_after_send ||
           ctx_ptr->is_tls_handshaking) {
            err_msg_ = "send error [not connected]";
            return false;
        }
        if (IsPendingSendFull(ctx_ptr, len)) {
            return false;
        }
        const size_t header_len = GetHeaderLen();
        size_t total_len = len + header_len;
        if (total_len == 0) {
            return true; // raw mode : there is nothing to send
        }

        ST_HEADER header;
        BuildHeader(&header, len);

        bool is_batched = false;
        if(!AddToSendBatch(ctx_ptr, header, data_ptr, len, &is_batched)) {
            return false;
        }
        if(is_batched) {
            return true;
        }
        int err = 0;
        const size_t sent_len = TrySendNow(ctx_ptr, header, data_ptr, len, &err);
        if(sent_len == total_len) {
            return true;
        }
        if((sock_usage_ == SOCK_USAGE_UDP_SERVER || sock_usage_ == SOCK_USAGE_UDP_CLIENT) &&
           err != 0 && err != EWOULDBLOCK && err != EAGAIN && err != EINTR) {
            // The system reports it only once : sending again could succeed and hide it.
            err_msg_ = "send error [" + std::string(strerror(err)) + "]";
            return false;
        }
        // TLS, the socket buffer is full, or an error : SendBuffer handles it.
        // puts the header in front.
        char* data_buffer = new char[total_len];
        memcpy(data_buffer, (char*)&header, header_len);
        if(len > 0) {
            memcpy(data_buffer+header_len, data_ptr, len);
        }
        bool is_ok = ctx_ptr->tls != nullptr ?
                     EncryptAndSend(ctx_ptr, data_buffer, total_len) :
                     SendBuffer(ctx_ptr, data_buffer + sent_len, total_len - sent_len);
        delete [] data_buffer;
        return is_ok;
    }

    //-------------------------------------------------------------------------
    // SIGPIPE must not kill the user process.
    void DisableSigPipe(SOCKET_T sock_fd) {
#ifdef SO_NOSIGPIPE
        int opt_on = 1;
        setsockopt(sock_fd, SOL_SOCKET, SO_NOSIGPIPE, &opt_on, sizeof(opt_on));
#else
        (void)sock_fd;
#endif
    }

    //-------------------------------------------------------------------------
    // returns false if path is empty or too long
    static bool BuildUnixAddr(const std::string& path, SOCKADDR_UN* addr) {
        memset((void *)addr, 0x00, sizeof(*addr));
        addr->sun_family = AF_UNIX;
        if(path.empty() || path.length() >= sizeof(addr->sun_path)) {
            return false; // do not use a truncated path
        }
        memcpy(addr->sun_path, path.c_str(), path.length() + 1);
        return true;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held (or no other thread is using the context)
    // Drops the data that is waiting to be sent.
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
    //udp server, client
    // Enlarges the buffers of the socket if they are smaller than max_data_len_.
    bool SetSockoptSndRcvBufUdp(SOCKET_T socket){
        int opt_cur = 0;
        int opt_val=max_data_len_ ; 
        SOCKLEN_T opt_len = sizeof(opt_cur) ;
        if (getsockopt(socket,SOL_SOCKET,SO_SNDBUF,
                   &opt_cur, &opt_len)==-1) {
            err_msg_ = "gsetsockopt SO_SNDBUF error ["  +
                        std::string(strerror(errno)) + "]";
            return false;
        }
        if(opt_val > opt_cur ) {
            if (setsockopt(socket,SOL_SOCKET,SO_SNDBUF,
                       (char*)&opt_val, sizeof(opt_val))==-1) {
                err_msg_ = "setsockopt SO_SNDBUF error ["  +
                            std::string(strerror(errno)) + "]";
                return false;
            }
        }
        if (getsockopt(socket,SOL_SOCKET,SO_RCVBUF,
                   &opt_cur, &opt_len)==-1) {
            err_msg_ = "setsockopt SO_RCVBUF error ["  + 
                        std::string(strerror(errno)) + "]";
            return false;
        }
        if(opt_val > opt_cur ) {
            if (setsockopt(socket,SOL_SOCKET,SO_RCVBUF,
                       (char*)&opt_val, sizeof(opt_val))==-1) {
                err_msg_ = "setsockopt SO_RCVBUF error ["  + 
                            std::string(strerror(errno)) + "]";
                return false;
            }
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // returns false if this connection is broken : the caller must close it.
    // (never invoke user callbacks here, ctx_lock is held)
    // Sends the data that is waiting, as much as the socket takes. Invoked if the socket is
    // writable. If everything was sent, the event for writing is switched off.
    bool SendPendingData(Context* ctx_ptr) {
        std::lock_guard<std::mutex> guard(ctx_ptr->ctx_lock);
        //ASOCK_LOG("lock !!\n");
        while(!ctx_ptr->pending_send_deque.empty()) {
            //ASOCK_LOG("pending send");
            PENDING_SENT pending_sent = ctx_ptr->pending_send_deque.front();
            ssize_t sent_len = 0;
            if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
                sent_len = sendto(ctx_ptr->socket,  pending_sent.pending_sent_data,
                                  pending_sent.pending_sent_len, 
                                  SEND_FLAGS, (struct sockaddr*)& pending_sent.udp_remote_addr,
                                  pending_sent.udp_remote_addr.GetLen()) ;
            } else if ( sock_usage_ == SOCK_USAGE_UDP_CLIENT ) {
                // UDP : all or nothing . no partial sent!
                sent_len = sendto(ctx_ptr->socket,  pending_sent.pending_sent_data,
                                  pending_sent.pending_sent_len, 
                                  SEND_FLAGS, 0, 0); // client : already set! (via connect)
            } else {
                sent_len = send(ctx_ptr->socket, pending_sent.pending_sent_data,
                                pending_sent.pending_sent_len, SEND_FLAGS) ;
            }
            if( sent_len > 0 ) {
                ctx_ptr->pending_send_size -= sent_len;
                if((size_t)sent_len == pending_sent.pending_sent_len) {
                    //ASOCK_LOG("all pending sent :" + std::to_string(pending_sent.pending_sent_len));
                    ctx_ptr->pending_send_size -= PENDING_SEND_ITEM_SIZE;
                    delete [] pending_sent.pending_sent_data;
                    ctx_ptr->pending_send_deque.pop_front();
                    if(ctx_ptr->pending_send_deque.empty()) {
                        //sent all data
                        ctx_ptr->is_sent_pending = false; 
                        if(ctx_ptr->files != nullptr && ctx_ptr->files->is_sender_active) {
                            break; // the event is still necessary, see StartFileSender()
                        }
#ifdef __APPLE__
                        if(!ControlKq(ctx_ptr, EVFILT_WRITE, EV_DELETE ) ||
                           !ControlKq(ctx_ptr, EVFILT_READ, EV_ADD)){
#elif __linux__
                        // SendPendingData
                        if(!ControlEpoll (ctx_ptr,EPOLLIN,EPOLL_CTL_MOD)){
#endif
                            return false;
                        }
                        break;
                    }
                } else {
                    //TCP : partial sent ---> the rest becomes the first one again
                    PENDING_SENT partial_pending_sent;
                    size_t alloc_len = pending_sent.pending_sent_len - sent_len;
                    partial_pending_sent.pending_sent_data = new char [alloc_len]; 
                    partial_pending_sent.pending_sent_len  = alloc_len;
                    memcpy(partial_pending_sent.pending_sent_data, 
                            pending_sent.pending_sent_data+sent_len, alloc_len);
                    //remove first.
                    delete [] pending_sent.pending_sent_data;
                    ctx_ptr->pending_send_deque.pop_front();
                    //push_front
                    ctx_ptr->pending_send_deque.push_front(partial_pending_sent);
                    break; //next time
                }
            } else if( sent_len < 0 ) {
                if ( errno == EWOULDBLOCK || errno == EAGAIN ) {
                    break; //next time
                } else if ( errno != EINTR ) {
                    const int err = errno;
                    err_msg_ = "send error ["  + std::string(strerror(err)) + "]";
                    if ( sock_usage_ != SOCK_USAGE_UDP_SERVER ) {
                        if(!IsClosedByPeer(err)) {
                            SetCloseReason(ctx_ptr, ASOCK_WHERE,
                                           "send error [" + std::string(strerror(err)) + "]");
                        }
                        return false; //error : closes only this connection
                    }
                    // udp server : drops only the datagram that can not be sent, and goes on
                    ctx_ptr->pending_send_size -=
                        pending_sent.pending_sent_len + PENDING_SEND_ITEM_SIZE;
                    delete [] pending_sent.pending_sent_data;
                    ctx_ptr->pending_send_deque.pop_front();
                    if(ctx_ptr->pending_send_deque.empty()) {
                        ctx_ptr->is_sent_pending = false;
#ifdef __APPLE__
                        return ControlKq(ctx_ptr, EVFILT_WRITE, EV_DELETE);
#elif __linux__
                        return ControlEpoll(ctx_ptr, EPOLLIN, EPOLL_CTL_MOD);
#endif
                    }
                }
            }
        } //while
        return true;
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
        while(ctx_ptr->recv_buffer.GetCumulatedLen()) {
            //invoke user specific implementation
            if(!ctx_ptr->is_packet_len_calculated ) {
                //only when calculation is necessary
                ctx_ptr->complete_packet_len = OnCalculateDataLen( ctx_ptr );
                if(ctx_ptr->complete_packet_len == INVALID_PACKET_LEN) {
                    return false; // protocol error : close this connection
                }
                ctx_ptr->is_packet_len_calculated = true;
            }
            if(ctx_ptr->complete_packet_len == asock::MORE_TO_COME) {
                ctx_ptr->is_packet_len_calculated = false;
                return true; //need to recv more
            } else if(ctx_ptr->complete_packet_len > ctx_ptr->recv_buffer.GetCumulatedLen()) {
                // The data was already received. If OnCalculateDataLen has enlarged the buffer,
                // recv will be called once more.
                // ASOCK_DBG_GREEN_LOG("(usg:" << this->sock_usage_ << ")sock:"
                //     << ctx_ptr->socket << " / need to recv more, buffer cumulated : "
                //     << ctx_ptr->recv_buffer.GetCumulatedLen() ) ;
                return true; //need to recv more
            } else {
                //got complete packet 
                // Usually the user gets the data in the receive buffer directly.
                // Nothing is received into it until the callback returns.
                std::unique_ptr<char[]> copied_packet;
                const char* complete_packet_data =
                    ctx_ptr->recv_buffer.GetContiguousData(ctx_ptr->complete_packet_len);
                if(complete_packet_data != nullptr) {
                    ctx_ptr->recv_buffer.ConsumeData(ctx_ptr->complete_packet_len);
                } else {
                    // It wraps around the end of the buffer : copy it.
                    copied_packet.reset(new (std::nothrow) char [ctx_ptr->complete_packet_len]);
                    if(copied_packet == nullptr) {
                        SetCloseReason(ctx_ptr, ASOCK_WHERE, "memory alloc failed!",
                                       EnumErrorLevel::LEVEL_ERROR);
                        return false;
                    }
                    if(cumbuffer::OP_RSLT_OK!= ctx_ptr->recv_buffer.GetData(
                        ctx_ptr->complete_packet_len, copied_packet.get() )) {
                        //error !
                        SetCloseReason(ctx_ptr, ASOCK_WHERE, ctx_ptr->recv_buffer.GetErrMsg(),
                                       EnumErrorLevel::LEVEL_ERROR);
                        ctx_ptr->is_packet_len_calculated = false;
                        return false;
                    }
                    complete_packet_data = copied_packet.get();
                }

                if(IsFileFrame(ParseHeader(complete_packet_data))) {
                    if(!HandleFileFrame(ctx_ptr, complete_packet_data + ASOCK_HEADER_SIZE,
                                        ctx_ptr->complete_packet_len - ASOCK_HEADER_SIZE)) {
                        return false; // protocol error : close this connection
                    }
                } else if(cb_on_recved_complete_packet_!=nullptr) {
                    //invoke user specific callback
                    cb_on_recved_complete_packet_ (ctx_ptr,
                              complete_packet_data + ASOCK_HEADER_SIZE ,
                              ctx_ptr->complete_packet_len - ASOCK_HEADER_SIZE );
                } else {
                    //invoke user specific implementation
                    OnRecvedCompleteData(ctx_ptr,
                               complete_packet_data + ASOCK_HEADER_SIZE , 
                               ctx_ptr->complete_packet_len - ASOCK_HEADER_SIZE );
                }
                // ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket
                //    << " / capacity : " << ctx_ptr->recv_buffer.GetCapacity()
                //    << " / total free : " << ctx_ptr->recv_buffer.GetTotalFreeSpace()
                //    << " / linear free : " << ctx_ptr->recv_buffer.GetLinearFreeSpace()
                //    << " / cumulated : " << ctx_ptr->recv_buffer.GetCumulatedLen() );

                ctx_ptr->is_packet_len_calculated = false;
                if(ctx_ptr->is_disconnect_requested) {
                    return false; // DisconnectById() was called
                }
                if(ctx_ptr->is_disconnect_after_send) {
                    ctx_ptr->recv_buffer.ReSet();
                    return true; // DisconnectAfterSendById() was called
                }
                if(!ctx_ptr->is_connected) {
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
                err_msg_ = "setsockopt error [" + option.text + " : " + std::string(strerror(errno)) + "]";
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

    // The socket is usually writable : the event for writing arrives again and again, and each
    // time the next pieces are sent. See HandleWritable().
    bool StartFileSender(Context* ctx_ptr) override {
#ifdef __APPLE__
        if(!ControlKq(ctx_ptr, EVFILT_WRITE, EV_ADD|EV_ENABLE )) {
#elif __linux__
        if(!ControlEpoll (ctx_ptr, EPOLLIN | EPOLLOUT , EPOLL_CTL_MOD)){
#endif
            return false;
        }
        ctx_ptr->files->is_sender_active = true;
        return true;
    }
    void StopFileSender(Context* ctx_ptr, bool is_finished) override {
        if(!is_finished) {
            return; // the event is necessary for the waiting data anyway
        }
        ctx_ptr->files->is_sender_active = false;
        if(!ctx_ptr->is_sent_pending) {
#ifdef __APPLE__
            ControlKq(ctx_ptr, EVFILT_WRITE, EV_DELETE );
#elif __linux__
            ControlEpoll (ctx_ptr, EPOLLIN, EPOLL_CTL_MOD);
#endif
        }
    }

    //-------------------------------------------------------------------------
    // TCP, IPC, and the UDP client. Invoked if the socket is writable.
    // returns false if this connection must be closed
    bool HandleWritable(Context* ctx_ptr) {
        if(!SendPendingData(ctx_ptr)) {
            return false;
        }
        NotifySendReady(ctx_ptr);
        {//lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            ResumeFileSender(ctx_ptr);
        }
        SendFilePieces(ctx_ptr); // if there is more, this event arrives again
        return true;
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
    // TCP, IPC only. The connection must be closed. err : errno after receiving
    void OnRecvError(Context* ctx_ptr, int err) {
        const std::string err_msg = "recv error [" + std::string(strerror(err)) + "]";
        err_msg_ = err_msg;
        if(!IsClosedByPeer(err)) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, err_msg);
        }
    }

    //-------------------------------------------------------------------------
    // TLS only
    // Receives once and handles the data. returns false if this connection must be closed
    bool RecvEncryptedData(Context* ctx_ptr) {
        char encrypted[TLS_RECV_LEN];
        const ssize_t recved_len = recv(ctx_ptr->socket, encrypted, sizeof(encrypted), 0);
        if(recved_len > 0) {
            return HandleEncryptedData(ctx_ptr, encrypted, recved_len);
        }
        if(recved_len == 0) {
            err_msg_ = "recv 0, client disconnected , fd:"
                    + std::to_string(ctx_ptr->socket);
            return false;
        }
        if(errno != EWOULDBLOCK && errno != EAGAIN && errno != EINTR) {
            OnRecvError(ctx_ptr, errno);
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // DisconnectAfterSendById() was called : nobody needs what the peer still sends. But it must be
    // received : if a socket with unread data is closed, the peer may lose what was sent to it.
    // returns false if this connection must be closed
    bool DiscardRecvedData(Context* ctx_ptr) {
        char discarded[TLS_RECV_LEN];
        const ssize_t recved_len = recv(ctx_ptr->socket, discarded, sizeof(discarded), 0);
        return recved_len > 0 ||
               (recved_len < 0 && (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR));
    }

    //-------------------------------------------------------------------------
    // TCP, IPC only. Invoked if the socket is readable. Receives once, and invokes the callback
    // for every complete packet. returns false if this connection must be closed
    bool RecvData(Context* ctx_ptr){
        if(ctx_ptr->is_disconnect_requested) {
            return false; // DisconnectById() was called
        }
        if(ctx_ptr->is_disconnect_after_send) {
            return DiscardRecvedData(ctx_ptr);
        }
        if(ctx_ptr->tls != nullptr) {
            return RecvEncryptedData(ctx_ptr);
        }

        // ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket  <<
        //     " / capacity : " << ctx_ptr->recv_buffer.GetCapacity()  <<
        //     " / total free : " << ctx_ptr->recv_buffer.GetTotalFreeSpace()  <<
        //     " / linear free : " << ctx_ptr->recv_buffer.GetLinearFreeSpace() <<
        //     " / cumulated : " << ctx_ptr->recv_buffer.GetCumulatedLen() );

        if(ctx_ptr->recv_buffer.GetCumulatedLen() == 0) {
            // Start at the front again : otherwise only the space up to the end of
            // the buffer is used, and one more recv is necessary.
            ctx_ptr->recv_buffer.ReSet();
        } else {
            // The rest of the packet follows : then the packet need not be copied.
            ctx_ptr->recv_buffer.MoveToFront(ctx_ptr->is_packet_len_calculated ?
                                             ctx_ptr->complete_packet_len : ASOCK_HEADER_SIZE);
        }
        size_t free_linear_len = ctx_ptr->recv_buffer.GetLinearFreeSpace();
        if(free_linear_len == 0) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, "no linear free space left");
            return false;
        }
        ssize_t recved_len = recv( ctx_ptr->socket,
                              ctx_ptr->recv_buffer.GetLinearAppendPtr(),
                                free_linear_len, 0);
        if( recved_len > 0) {
            // ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket
            //    << " / want to recv : " << free_linear_len
            //    << " / actual recved :" << recved_len );

            ctx_ptr->recv_buffer.IncreaseData(recved_len);
            return HandleRecvedPackets(ctx_ptr);
        } else if( recved_len == 0 ) {
            err_msg_ = "recv 0, client disconnected , fd:"
                    + std::to_string(ctx_ptr->socket);
            ASOCK_DBG_LOG(err_msg_);
            return false ;
        } else if( errno != EWOULDBLOCK && errno != EAGAIN && errno != EINTR ) {
            OnRecvError(ctx_ptr, errno);
            return false ;
        }
        return true ;
    }

    //-------------------------------------------------------------------------
    // UDP only. Invoked if the socket is readable. Receives one datagram and invokes the callback,
    // which gets the data where it was received, without copying it.
    // An invalid datagram is dropped, it must not affect the others.
    // returns false if nothing was left to receive
    bool RecvfromData(Context* ctx_ptr) {

        // In case of UDP, you need to know the maximum receivable size in advance and allocate a buffer.

        SOCKLEN_T addrlen = sizeof(ctx_ptr->client_addr);
        ssize_t recved_len = recvfrom(ctx_ptr->socket, //--> is listen_socket_
                                ctx_ptr->recv_buffer.GetLinearAppendPtr(),
                                max_data_len_ ,
                                0,
                                (struct sockaddr *)&ctx_ptr->client_addr,
                                &addrlen ); 
        if( recved_len >= 0 && recved_len < (ssize_t)ASOCK_HEADER_SIZE ) {
            ReportWarning(ASOCK_WHERE, "invalid datagram received (too short)", ctx_ptr);
            return true; // drop it
        }
        if( recved_len > 0) {
            // ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket
            //     << " / actual recved :" << recved_len );

            //udp got complete packet
            // IncreaseData() is not called : the next datagram is received to the same place.
            const char* complete_packet_data = ctx_ptr->recv_buffer.GetLinearAppendPtr();

            // malformed, or truncated because the buffer is smaller than the datagram
            const size_t data_len = ParseHeader(complete_packet_data);
            if(data_len != (size_t)recved_len - ASOCK_HEADER_SIZE) {
                ReportWarning(ASOCK_WHERE, "invalid datagram received (malformed or truncated)",
                              ctx_ptr);
                return true; // drop it
            }

            if(cb_on_recved_complete_packet_!=nullptr) {
                //invoke user specific callback
                cb_on_recved_complete_packet_ (ctx_ptr, complete_packet_data + ASOCK_HEADER_SIZE ,
                                               recved_len - ASOCK_HEADER_SIZE);
            } else {
                //invoke user specific implementation
                OnRecvedCompleteData(ctx_ptr,complete_packet_data + ASOCK_HEADER_SIZE ,
                             recved_len - ASOCK_HEADER_SIZE);
            }

            // ASOCK_DBG_LOG("(usg:" << this->sock_usage_ << ")sock:" << ctx_ptr->socket
            //     << " / capacity : " << ctx_ptr->recv_buffer.GetCapacity()
            //     << " / total free : " << ctx_ptr->recv_buffer.GetTotalFreeSpace()
            //     << " / linear free : " << ctx_ptr->recv_buffer.GetLinearFreeSpace()
            //     << " / cumulated : " << ctx_ptr->recv_buffer.GetCumulatedLen());
        }
        return recved_len >= 0;
    } //udp

#ifdef __APPLE__
    // Adds or removes an event of the socket.
    // events : EVFILT_READ or EVFILT_WRITE. fflags : EV_ADD, EV_DELETE...
    bool ControlKq(Context* ctx_ptr,uint32_t events,uint32_t fflags) {
        struct  kevent kq_event;
        memset(&kq_event, 0, sizeof(struct kevent));
        EV_SET(&kq_event, ctx_ptr->socket, events,fflags , 0, 0, ctx_ptr); 
        //udata = ctx_ptr

        // Every server thread has its own kqueue. A client has only one.
        const int kq_fd = ctx_ptr->kq_fd != -1 ? ctx_ptr->kq_fd : kq_fd_;
        int result = kevent(kq_fd, &kq_event, 1, NULL, 0, NULL);
        if (result == -1) {
            err_msg_ = "kevent error [" + std::string(strerror(errno)) + "]";
            return false; 
        }
        return true;
        //man:Re-adding an existing event will modify the parameters of the
        //    original event, and not result in a duplicate entry.
    }
#elif __linux__
    // Sets the events to wait for. op : EPOLL_CTL_ADD, EPOLL_CTL_MOD or EPOLL_CTL_DEL
    bool ControlEpoll(Context* ctx_ptr , uint32_t events, int op) {
        struct  epoll_event ev_client{};
        ev_client.data.fd    = ctx_ptr->socket;
        ev_client.events     = events ;
        ev_client.data.ptr   = ctx_ptr;

        // Every server thread has its own epoll. A client has only one.
        const int ep_fd = ctx_ptr->ep_fd != -1 ? ctx_ptr->ep_fd : ep_fd_;
        if(epoll_ctl(ep_fd, op, ctx_ptr->socket, &ev_client)<0) {
            err_msg_ = "socket:" + std::to_string(ctx_ptr->socket) 
                    + " / error [" + std::string(strerror(errno)) + "]";
            return false; 
        }
        return true;
    }
#endif

    //-------------------------------------------------------------------------
    // A Context for a new client : a used one from the cache, or a new one.
    // returns nullptr if there is not enough memory
    Context* PopClientContextFromCache() {
        Context* ctx_ptr = nullptr;
        {//lock scope
            std::lock_guard<std::mutex> lock(ctx_cache_lock_);
            if (!queue_ctx_cache_.empty()) {
                ctx_ptr = queue_ctx_cache_.front();
                queue_ctx_cache_.pop();
                return ctx_ptr;
            }
        }
        ctx_ptr = new (std::nothrow) Context();
        if(!ctx_ptr) {
            err_msg_ = "Context alloc failed !";
            return nullptr;
        }
        if ( cumbuffer::OP_RSLT_OK != ctx_ptr->recv_buffer.Init(max_data_len_) ) {
            err_msg_  = std::string("cumBuffer Init error : ") + 
                std::string(ctx_ptr->recv_buffer.GetErrMsg());
            delete ctx_ptr;
            return nullptr;
        }
        return ctx_ptr ;
    }
    //-------------------------------------------------------------------------
    // The connection is closed : resets the Context and keeps it for a new client.
    // The caller closes the socket.
    void PushClientContextToCache(Context* ctx_ptr) {
        //reset
        {//lock scope
            std::lock_guard<std::mutex> ctx_guard(ctx_ptr->ctx_lock);
            ctx_ptr->recv_buffer.ReSet();
            if(ctx_ptr->recv_buffer.GetCapacity() > max_data_len_) {
                // do not keep the memory of a big packet in the cache
                ctx_ptr->recv_buffer.Init(max_data_len_);
            }
            ctx_ptr->socket = -1;
            ctx_ptr->is_packet_len_calculated = false;
            ctx_ptr->is_connected = false;
            ctx_ptr->is_disconnect_requested = false;
            ctx_ptr->is_disconnect_after_send = false;
            ctx_ptr->is_write_closed = false;
            ctx_ptr->complete_packet_len = 0;
            ctx_ptr->searched_len = 0;
            ctx_ptr->tls.reset();
            ctx_ptr->is_tls_handshaking = false;
            ctx_ptr->is_ws_handshaking = false;
            ctx_ptr->websocket.reset();
            ctx_ptr->files.reset();
            TakeCloseReason(ctx_ptr);
            ClearPendingSend(ctx_ptr);
        }
        std::lock_guard<std::mutex> lock(ctx_cache_lock_);
        queue_ctx_cache_.push(ctx_ptr);
    }

    //-------------------------------------------------------------------------
    // The server threads must not be running. Closes the connections that still exist, and deletes
    // all Contexts.
    void ClearClientCache() {
        std::lock_guard<std::mutex> lock(ctx_cache_lock_);
        while(!queue_ctx_cache_.empty() ) {
            Context* ctx_ptr = queue_ctx_cache_.front();
            ClearPendingSend(ctx_ptr);
            delete ctx_ptr;
            queue_ctx_cache_.pop();
        }
        // If the server stops first, some contexts may not be in queue_ctx_cache_
        for (auto& p : map_sock_ctx_){
            Context* ctx_ptr = p.second;
            CloseTls(ctx_ptr);
            close(p.first); // so that the connected client notices that the server has stopped
            ClearPendingSend(ctx_ptr);
            delete ctx_ptr;
        }
        map_sock_ctx_.clear(); // the destructor calls this again
    }
    /// @endcond
};
} //namespace
#endif
