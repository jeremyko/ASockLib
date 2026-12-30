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

#ifndef ASOCKNIXCLIENT_HPP
#define ASOCKNIXCLIENT_HPP


#include <atomic>
#include <cassert>
#include <cstdlib>
#include <string>
#include <thread>
#include <functional>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/time.h>
#include <chrono>
#include "asock_nix_base.hpp"

////////////////////////////////////////////////////////////////////////////////
namespace asock {

/// The functions that all clients have. Use one of the derived classes.
class ASockClientBase : public ASockNixBase{
public :
    /// Disconnects from the server.
    /// In case of inheritance usage, call Disconnect() before your object is destroyed : your
    /// overrides are already gone when this is executed.
    virtual ~ASockClientBase() {
        Disconnect();
    }

    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for the end of the connection.
    /// It is invoked instead of OnDisconnectedFromServer(), see there for the details.
    /// Call this before connecting.
    /// @return false if cb is null
    bool SetCbOnDisconnectedFromServer(std::function<void()> cb) {
        //for composition usage 
        if(cb != nullptr) {
            cb_on_disconnected_from_server_ = cb;
        } else {
            err_msg_ = "callback is null";
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    /// Sends one packet to the server.
    /// Can be called by any thread, also within the callbacks. Does not wait : what the system
    /// can not take now is sent later, in the same order.
    /// @param data  your data, it is copied if necessary
    /// @param len   length of your data, without the header
    /// @return false if not connected, if the packet is larger than SetMaxPacketLen(), or if too
    ///         much data is waiting (see SetMaxPendingSendSize()).
    ///         true does not mean that the server received it.
    bool SendToServer (const char* data, size_t len) {
        if ( !is_connected_ ) {
            err_msg_ = "not connected";
            return false;
        }
        return SendData(&client_ctx_, data, len);
    }

    //-------------------------------------------------------------------------
    /// Sends a file to the server.
    /// TCP, TLS, IPC only. Can be called by any thread, also within the callbacks.
    /// Opens the file and returns : it is sent later, piece by piece, by the client thread. The
    /// result is given to OnFileSent(). Do not change the file, and do not call Disconnect()
    /// before that.
    /// Several files are sent one after another. Packets can be sent meanwhile, they go between
    /// the pieces : a packet that you send after this call may arrive before the file.
    /// Every file stays open until it was sent, so do not add thousands of them at once.
    /// The server decides in OnFileOffered() if it wants the file.
    /// @param path  the server gets only the name of the file, without folders. Windows : UTF-8
    /// @return false if not connected, or if the file can not be opened
    bool SendFileToServer(const std::string& path) {
        if (is_raw_mode_) {
            err_msg_ = "send error [raw mode can not send files]";
            return false;
        }
        if (sock_usage_ == SOCK_USAGE_UDP_CLIENT) {
            err_msg_ = "send error [udp can not send files]";
            return false;
        }
        const std::shared_ptr<OutgoingFile> file = OpenFileToSend(path);
        if (file == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
        return AddFileToSend(&client_ctx_, file);
    }

    //-------------------------------------------------------------------------
    /// Memory used by the data that waits to be sent, see SetMaxPendingSendSize().
    /// @return bytes. 0 : everything was given to the system
    size_t GetPendingSendSize() {
        return client_ctx_.pending_send_size;
    }

    //-------------------------------------------------------------------------
    /// The socket of this client, for example to set an option.
    /// Do not close it, and do not send or receive with it.
    SOCKET_T  GetSocket () {
        return  client_ctx_.socket ; 
    }

    //-------------------------------------------------------------------------
    /// Reads an option of the socket, see SetSocketOption(). Can be called by any thread.
    /// Options that are on or off : use a bool. As an int, it is not 1 on every system.
    /// @param level       for example SOL_SOCKET or IPPROTO_TCP
    /// @param name        for example SO_RCVBUF
    /// @param[out] value  an int, a bool, or the struct that the system uses for this option
    /// @return false if the client is not connected, or if the system refuses it
    template <typename T>
    bool GetSocketOption(int level, int name, T* value) {
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
        if (!is_connected_ || client_ctx_.socket == NO_SOCKET) {
            err_msg_ = "error [not connected]";
            return false;
        }
        if (!GetOption(client_ctx_.socket, level, name, value)) {
            err_msg_ = "getsockopt error [" + std::string(strerror(errno)) + "]";
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    /// Is the client connected?
    bool IsConnected() {
        if (is_connected_ && is_client_thread_running_) {
            return true;
        }
        return false;
    }

    //-------------------------------------------------------------------------
    /// Disconnects from the server and waits for the client thread to terminate.
    /// Data that is still waiting to be sent is dropped. OnDisconnectedFromServer() is not
    /// invoked. The client can connect again afterwards.
    /// If this is called within a callback (= client thread), the thread exits
    /// after the callback returns.
    void Disconnect() {
        is_connected_ = false;
        client_ctx_.is_connected = false;
        if(client_thread_id_ == std::this_thread::get_id()) {
            return; // the thread closes the socket when it exits
        }
        std::lock_guard<std::mutex> lock(disconnect_lock_);
        if(client_thread_.joinable()) {
            client_thread_.join();
        }
        CloseClient();
    }

private :
    /// @cond INTERNAL
    // nullptr : OnDisconnectedFromServer() is invoked instead.
    std::function<void()> cb_on_disconnected_from_server_ {nullptr} ;
    /// @endcond
    /// Inheritance usage : override this to be notified if the connection is lost.
    /// Invoked by the client thread if the server closed the connection or an error occurred,
    /// but not if you called Disconnect(). To connect again, use another thread : this one ends
    /// after the callback has returned.
    virtual void  OnDisconnectedFromServer() {}
    /// @cond INTERNAL

    //-------------------------------------------------------------------------
    // Closes the socket and drops the data that is waiting. Has no effect if it is closed already.
    void CloseSocket() {
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
        client_ctx_.is_connected = false;
        if(client_ctx_.socket >= 0 ) {
            CloseTls(&client_ctx_);
            close(client_ctx_.socket);
        }
        // Must be reset, otherwise a reused fd of someone else is closed later.
        client_ctx_.socket = -1;
        client_ctx_.tls.reset();
        ClearPendingSend(&client_ctx_);
    }

    //-------------------------------------------------------------------------
    // The client thread must not be running.
    // Releases everything that belongs to the connection.
    void CloseClient() {
        CloseSocket();
#ifdef __APPLE__
        delete kq_events_ptr_;
        kq_events_ptr_ = nullptr;
        if(kq_fd_ != -1) {
            close(kq_fd_);
            kq_fd_ = -1;
        }
#elif __linux__
        delete ep_events_;
        ep_events_ = nullptr;
        if(ep_fd_ != -1) {
            close(ep_fd_);
            ep_fd_ = -1;
        }
#endif
        client_ctx_.is_packet_len_calculated = false;
        client_ctx_.complete_packet_len = 0;
        client_ctx_.searched_len = 0;
        client_ctx_.files.reset();
        client_ctx_.user_data.reset();
    }

    //-------------------------------------------------------------------------
    // The connection is established : starts the thread that receives, and sends what is waiting.
    bool RunClientThread(){
#ifdef __APPLE__
        kq_events_ptr_ = new struct kevent;
        memset(kq_events_ptr_, 0x00, sizeof(struct kevent) );
        kq_fd_ = kqueue();
        if (kq_fd_ == -1) {
            err_msg_ = "kqueue error ["  + std::string(strerror(errno)) + "]";
            return false;
        }
        if(!ControlKq(&client_ctx_, EVFILT_READ, EV_ADD )) {
            return false;
        }
#elif __linux__
        ep_events_ = new struct epoll_event;
        memset(ep_events_, 0x00, sizeof(struct epoll_event) );
        ep_fd_ = epoll_create1(0);
        if ( ep_fd_== -1) {
            err_msg_ = "epoll create error ["  + std::string(strerror(errno)) + "]";
            return false;
        }
        // RunClientThread
        if(!ControlEpoll( &client_ctx_, EPOLLIN  , EPOLL_CTL_ADD )) {
            return false;
        }
#endif
        // Set these before the thread starts : it may finish immediately.
        client_ctx_.is_connected = true;
        is_connected_ = true;
        is_client_thread_running_ = true;
        client_thread_ = std::thread(&ASockClientBase::ClientThreadRoutine, this);
        return true;
    }

    //-------------------------------------------------------------------------
    // The client thread. It ends if the connection is lost, or if Disconnect() was called.
    void ClientThreadRoutine(){
        client_thread_id_ = std::this_thread::get_id();
        // Data that arrived together with the end of the handshake : no event reports it.
        bool is_ok = client_ctx_.tls == nullptr || HandleDecryptedData(&client_ctx_);
        while(is_connected_ && is_ok) {
            is_ok = ProcessEvent();
        } //while
        // is_connected_ is false here if Disconnect() was called by the user.
        bool is_closed_by_user = !is_connected_.exchange(false);
        CloseSocket();
        if(!is_closed_by_user) {
            FailFiles(&client_ctx_);
            InvokeServerDisconnectedHandler();
        }
        is_client_thread_running_ = false;
        client_thread_id_ = std::thread::id();
        ASOCK_DBG_LOG("client thread exited");
    }

    //-------------------------------------------------------------------------
    // returns false if the connection is closed or broken
    // Waits for an event for 10 ms (at most) and handles it. The time is short, because the thread
    // must notice that Disconnect() was called.
    bool ProcessEvent() {
#ifdef __APPLE__
        struct timespec ts;
        ts.tv_sec  =0;
        ts.tv_nsec =10000000;
        int event_cnt = kevent(kq_fd_, NULL, 0, kq_events_ptr_, 1, &ts);
#elif __linux__
        int event_cnt = epoll_wait(ep_fd_, ep_events_, 1, 10 );
#endif
        if (event_cnt < 0) {
            if (errno == EINTR) {
                return true; // interrupted by a signal
            }
#ifdef __APPLE__
            err_msg_ = "kevent error ["  + std::string(strerror(errno)) + "]";
#elif __linux__
            err_msg_ = "epoll wait error [" + std::string(strerror(errno)) + "]";
#endif
            ASOCK_ELOG(err_msg_);
            return false;
        }
        if (event_cnt == 0) {
            return true; // timeout : the event struct holds an old event
        }
#ifdef __APPLE__
        // EV_EOF : unread data may still remain.
        // -> RecvData returns false after all data has been read.
        bool is_readable = (EVFILT_READ == kq_events_ptr_->filter);
        bool is_writable = (EVFILT_WRITE == kq_events_ptr_->filter);
        bool is_error    = (kq_events_ptr_->flags & EV_ERROR) ||
                           ((is_writable || sock_usage_ == SOCK_USAGE_UDP_CLIENT) &&
                            (kq_events_ptr_->flags & EV_EOF));
#elif __linux__
        bool is_readable = ep_events_->events & EPOLLIN;
        bool is_writable = ep_events_->events & EPOLLOUT;
        bool is_error    = !is_readable && (ep_events_->events & (EPOLLERR | EPOLLHUP));
#endif
        if (is_error) {
            return false;
        }
        if (is_readable) {
            bool is_recved = (sock_usage_ == SOCK_USAGE_UDP_CLIENT) ?
                             RecvfromData(&client_ctx_) : RecvData(&client_ctx_);
            if (!is_recved) {
                return false;
            }
            if (!is_connected_) {
                return true; // Disconnect() was called in the callback
            }
        }
        if (is_writable) {
            return HandleWritable(&client_ctx_);
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // The connection was lost. Not invoked if the user called Disconnect().
    void InvokeServerDisconnectedHandler() {
        if(cb_on_disconnected_from_server_!=nullptr) {
            cb_on_disconnected_from_server_();
        } else {
            OnDisconnectedFromServer();
        }
    }

protected :
    std::string server_ipc_socket_path_ ="";

    std::atomic<bool> is_connected_ {false}; // false : the client thread must end
    Context     client_ctx_;
    std::string server_ip_ ;  // or the host name
    int         server_port_ {-1};
    SocketAddress udp_server_addr_ ;
    SOCKADDR_UN ipc_conn_addr_   ;
    std::atomic<bool> is_client_thread_running_ {false}; // see IsConnected()
    std::thread client_thread_ ;
    // To find out if a function is called within a callback. Empty : no thread
    std::atomic<std::thread::id> client_thread_id_ {std::thread::id()};
    std::mutex  disconnect_lock_ ; // several threads may call Disconnect() at once

    //-------------------------------------------------------------------------
    // See ASockOptionBase.
    bool ChangeSocketOptions(const std::vector<SocketOption>& options) override {
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
        if (is_connected_ && client_ctx_.socket != NO_SOCKET &&
            !ApplySocketOptions(client_ctx_.socket, options)) {
            return false;
        }
        KeepSocketOptions(options);
        return true;
    }

    //-------------------------------------------------------------------------
    // Must be called before a new socket is created : release the former connection.
    // returns false if this is called within a callback
    bool PrepareConnect() {
        if(client_thread_id_ == std::this_thread::get_id()) {
            err_msg_ = "error : can not reconnect within a callback" ;
            return false;
        }
        Disconnect();
        return true;
    }

    //-------------------------------------------------------------------------
    // Connects to the server that the derived class has set, and starts the client thread.
    // If it fails, everything is released again. IPC : client_ctx_.socket must be created before.
    bool ConnectToServer() {
        if(!TryConnect()) {
            CloseClient();
            is_connected_ = false;
            return false;
        }
        return true;
    }

private :
    //-------------------------------------------------------------------------
    // TCP, UDP only. Finds the addresses of the server and creates client_ctx_.socket.
    // TCP : it is connected already. UDP : nobody knows which address answers, so an IPv4 one is
    // preferred, for servers that do not use IPv6.
    bool OpenSocket(const std::chrono::steady_clock::time_point& deadline) {
        std::vector<SocketAddress> addresses;
        std::string err_msg;
        if (!ResolveHost(server_ip_, server_port_, deadline,
                         [](int error) { return std::string(gai_strerror(error)); },
                         &addresses, &err_msg)) {
            err_msg_ = err_msg;
            return false;
        }
        if (sock_usage_ == SOCK_USAGE_UDP_CLIENT) {
            udp_server_addr_ = addresses[0];
            for (const SocketAddress& address : addresses) {
                if (address.v4.sin_family == AF_INET) {
                    udp_server_addr_ = address;
                    break;
                }
            }
            client_ctx_.socket = socket(udp_server_addr_.v4.sin_family, SOCK_DGRAM, 0);
            return true; // the caller checks it
        }
        AddressConnector connector;
        std::string option_err_msg;
        client_ctx_.socket = connector.Connect(addresses, deadline,
                                               [this, &option_err_msg](SOCKET_T sock) {
            DisableSigPipe(sock);
            if (!ApplySocketOptions(sock, socket_options_)) {
                option_err_msg = GetLastErrMsg();
                return false;
            }
            return SetSocketNonBlocking(sock);
        });
        if (client_ctx_.socket != NO_SOCKET) {
            return true;
        }
        if (!option_err_msg.empty()) {
            err_msg_ = option_err_msg;
            return false;
        }
        if (connector.errors.size() < addresses.size()) {
            err_msg_ = "connect timeout";
            return false;
        }
        for (const auto& error : connector.errors) {
            std::string ip;
            if (addresses.size() > 1 && GetAddressText(error.first, &ip, nullptr)) {
                ip += " : ";
            }
            err_msg += (err_msg.empty() ? "" : ", ") + ip + strerror(error.second);
        }
        err_msg_ = "connect error [" + err_msg + "]";
        return false;
    }

    //-------------------------------------------------------------------------
    // returns false if it failed : the caller releases everything.
    bool TryConnect() {
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(connect_timeout_secs_);
        if( sock_usage_ != SOCK_USAGE_IPC_CLIENT && !OpenSocket(deadline)) {
            return false;
        }
        if( client_ctx_.socket < 0 ) {
            err_msg_ = "error : server socket is invalid" ;
            return false;
        }   
        DisableSigPipe(client_ctx_.socket);
        if(!SetSocketNonBlocking (client_ctx_.socket)) {
            return  false;
        }
        // max_data_len_ may differ from the former connection
        if(cumbuffer::OP_RSLT_OK != client_ctx_.recv_buffer.Init(max_data_len_) ) {
            err_msg_ = std::string("cumBuffer Init error :") +
                       std::string(client_ctx_.recv_buffer.GetErrMsg());
            return false;
        }
        int result = -1;
        if ( sock_usage_ == SOCK_USAGE_IPC_CLIENT ) {
            if(!ApplySocketOptions(client_ctx_.socket, socket_options_)) {
                return false;
            }
            result = connect(client_ctx_.socket,(SOCKADDR*)&ipc_conn_addr_,
                             (SOCKLEN_T)sizeof(SOCKADDR_UN)) ; 
        } else if ( sock_usage_ == SOCK_USAGE_TCP_CLIENT ) {
            result = 0; // see OpenSocket()
        } else if ( sock_usage_ == SOCK_USAGE_UDP_CLIENT ) {
            if(!SetSockoptSndRcvBufUdp(client_ctx_.socket) ||
               !ApplySocketOptions(client_ctx_.socket, socket_options_)) {
                return false;
            }
            result = connect(client_ctx_.socket,(SOCKADDR*)&udp_server_addr_,
                             udp_server_addr_.GetLen()) ;
        } else {
            err_msg_ = "invalid socket usage" ;
            return false;
        }
        if ( result < 0) {
            if (errno != EINPROGRESS) {
                err_msg_ = "connect error [" + std::string(strerror(errno))+ "]";
                return false;
            }
        }
        if (result == 0) {
            return StartTls(deadline) && RunClientThread();
        }
        // poll : unlike select there is no FD_SETSIZE limit
        struct pollfd poll_fd;
        poll_fd.fd = client_ctx_.socket;
        poll_fd.events = POLLOUT;
        do {
            poll_fd.revents = 0;
            result = poll(&poll_fd, 1, GetRemainedMs(deadline));
        } while (result < 0 && errno == EINTR);
        if (result == 0 ) {
            err_msg_ = "connect timeout";
            return false;
        } else if (result< 0) {
            err_msg_ = "connect error [" + std::string(strerror(errno)) + "]";
            return false;
        }
        int  socketerror = 0;
        SOCKLEN_T  len = sizeof(socketerror);
        if (getsockopt(client_ctx_.socket, SOL_SOCKET, SO_ERROR, &socketerror, &len) < 0) {
            err_msg_ = "connect error [" + std::string(strerror(errno)) + "]";
            return false;
        }
        if (socketerror) {
            err_msg_ = "connect error [" + std::string(strerror(socketerror)) + "]";
            return false;
        }
        return StartTls(deadline) && RunClientThread();
    }

    //-------------------------------------------------------------------------
    // The timeout for poll. 0 if the deadline is over
    static int GetRemainedMs(const std::chrono::steady_clock::time_point& deadline) {
        long long remained_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now()).count();
        return remained_ms > 0 ? (int)remained_ms : 0;
    }

    //-------------------------------------------------------------------------
    // Waits until the handshake is completed. Does nothing without TLS.
    // The client thread is not running yet.
    bool StartTls(const std::chrono::steady_clock::time_point& deadline) {
        if (!InitTls() || !CreateTlsSession(&client_ctx_.tls)) {
            return false;
        }
        if (client_ctx_.tls == nullptr) {
            return true;
        }
        std::vector<char> to_send;
        size_t sent_len = 0;
        while (true) {
            const EnumTlsResult result = client_ctx_.tls->Handshake();
            if (!client_ctx_.tls->TakeEncrypted(&to_send)) {
                err_msg_ = client_ctx_.tls->GetErrMsg();
                return false;
            }
            while (sent_len < to_send.size()) {
                const ssize_t len = send(client_ctx_.socket, to_send.data() + sent_len,
                                         to_send.size() - sent_len, SEND_FLAGS);
                if (len > 0) {
                    sent_len += len;
                } else if (result == EnumTlsResult::TLS_FAILED) {
                    break; // the reason is more important than this error
                } else if (!WaitForHandshake(POLLOUT, deadline, "send")) {
                    return false;
                }
            }
            if (result == EnumTlsResult::TLS_OK) {
                return true;
            }
            if (result != EnumTlsResult::TLS_NEED_MORE) {
                err_msg_ = client_ctx_.tls->GetErrMsg();
                return false;
            }
            char encrypted[TLS_RECV_LEN];
            ssize_t recved_len = 0;
            while ((recved_len = recv(client_ctx_.socket, encrypted, sizeof(encrypted), 0)) < 0) {
                if (!WaitForHandshake(POLLIN, deadline, "recv")) {
                    return false;
                }
            }
            if (recved_len == 0) {
                err_msg_ = "tls handshake error [disconnected by the server]";
                return false;
            }
            if (!client_ctx_.tls->PutEncrypted(encrypted, recved_len)) {
                err_msg_ = client_ctx_.tls->GetErrMsg();
                return false;
            }
        } //while
    }

    //-------------------------------------------------------------------------
    // send or recv has just failed : errno is its result.
    // Waits until the socket is readable or writable (events).
    // returns false if the time is over or the connection is broken, otherwise try again
    bool WaitForHandshake(short events, const std::chrono::steady_clock::time_point& deadline,
                          const char* what) {
        if (errno == EINTR) {
            return true;
        }
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            err_msg_ = std::string("tls handshake ") + what + " error [" + strerror(errno) + "]";
            return false;
        }
        struct pollfd poll_fd;
        poll_fd.fd = client_ctx_.socket;
        poll_fd.events = events;
        poll_fd.revents = 0;
        if (poll(&poll_fd, 1, GetRemainedMs(deadline)) == 0) {
            err_msg_ = "tls handshake timeout";
            return false;
        }
        return true;
    }
    /// @endcond
};
} //namespace
#endif
