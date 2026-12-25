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

#ifndef ASOCKNIXSERVER_HPP
#define ASOCKNIXSERVER_HPP

#include <thread>
#include <signal.h>
#include "asock_nix_base.hpp"

////////////////////////////////////////////////////////////////////////////////
namespace asock {

class ASockServerBase : public ASockNixBase{
public :
    // In case of inheritance usage, call StopServer() before your object is
    // destroyed : your overrides are already gone when this is executed.
    virtual ~ASockServerBase() {
        StopServer();
    }

    //-------------------------------------------------------------------------
    bool  SetCbOnClientConnected(std::function<void(Context*)> cb) {
        if (cb != nullptr) {
            cb_on_client_connected_ = cb;
        } else {
            err_msg_ = "callback is null";
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    bool  SetCbOnClientDisconnected(std::function<void(Context*)> cb) {
        if(cb != nullptr) {
            cb_on_client_disconnected_ = cb;
        } else {
            err_msg_ = "callback is null";
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // TCP, IPC only. Can be called by any thread at any time while this object exists.
    // connection_id : Context::connection_id, read it within a callback.
    // Returns false if that connection is closed. The data never goes to another client.
    bool SendDataById(uint64_t connection_id, const char* data_ptr, size_t len) {
        std::unique_lock<std::mutex> ctx_guard;
        Context* ctx_ptr = connections_.FindAndLock(connection_id, ctx_guard);
        if (ctx_ptr == nullptr) {
            err_msg_ = "send error [not connected]";
            return false;
        }
        return SendDataLocked(ctx_ptr, data_ptr, len);
    }

    //-------------------------------------------------------------------------
    // How much memory does the data use that waits to be sent to this client?
    // See SetMaxPendingSendSize(). 0 : everything was given to the system.
    // Returns false if that connection is closed.
    bool GetPendingSendSizeById(uint64_t connection_id, size_t* pending_size) {
        std::unique_lock<std::mutex> ctx_guard;
        Context* ctx_ptr = connections_.FindAndLock(connection_id, ctx_guard);
        if (ctx_ptr == nullptr || !ctx_ptr->is_connected) {
            err_msg_ = "error [not connected]";
            return false;
        }
        *pending_size = ctx_ptr->pending_send_size;
        return true;
    }

    //-------------------------------------------------------------------------
    // TCP, IPC only. Can be called by any thread at any time while this object exists.
    // Requests to close that connection and returns without waiting. The server thread
    // closes it, as soon as a running callback of this connection has returned, and
    // invokes the disconnected callback. From now on, SendData() fails and no more
    // packets of this client are given to you.
    // Data that is still waiting to be sent is dropped, see GetPendingSendSizeById().
    // Returns false if that connection is already closed.
    bool DisconnectById(uint64_t connection_id) {
        std::unique_lock<std::mutex> ctx_guard;
        Context* ctx_ptr = connections_.FindAndLock(connection_id, ctx_guard);
        if (ctx_ptr == nullptr || !ctx_ptr->is_connected) {
            err_msg_ = "error [not connected]";
            return false;
        }
        RequestDisconnect(ctx_ptr);
        return true;
    }

    //-------------------------------------------------------------------------
    bool  IsServerRunning(){
        return is_server_running_;
    }

    //-------------------------------------------------------------------------
    // If this is called within a callback (= server thread), the server thread stops
    // after the callback returns. The rest is released by the next StopServer() call
    // or by the destructor.
    void  StopServer() {
        is_need_server_run_ = false;
        if(server_thread_id_ == std::this_thread::get_id()) {
            return;
        }
        std::lock_guard<std::mutex> lock(stop_lock_);
        if(server_thread_.joinable()) {
            server_thread_.join();
        }
        ClearServer();
    }
    //-------------------------------------------------------------------------
    size_t GetMaxEventCount(){
        return max_event_ ;
    }
    //-------------------------------------------------------------------------
    int GetCountOfClients(){
        return client_cnt_;
    }

private:
    std::atomic<int>  client_cnt_ {0};
    SOCKET_T          listen_socket_ {-1};
    std::thread       server_thread_ ;
    std::atomic<std::thread::id> server_thread_id_ {std::thread::id()};
    std::mutex        stop_lock_ ;
    ConnectionTable   connections_ ;
    std::string       bound_ipc_path_ ; // the socket file that this server created
    std::atomic<bool> is_need_server_run_ {true};
#if defined __APPLE__ || defined __linux__
    Context*  listen_context_ptr_ {nullptr};

    std::function<void(Context*)> cb_on_client_connected_ {nullptr};
    std::function<void(Context*)> cb_on_client_disconnected_ {nullptr};
    //for inheritance : Implement these virtual functions.
    virtual void OnClientConnected(Context*) {};
    virtual void OnClientDisconnected(Context*) {};
#endif

    //-------------------------------------------------------------------------
    // The server thread must not be running.
    void ClearServer(){
        // Other threads may still be sending : they fail from now on.
        for (auto& p : map_sock_ctx_) {
            connections_.Remove(p.second);
            std::lock_guard<std::mutex> lock(p.second->ctx_lock);
            p.second->is_connected = false;
        }
#ifdef __APPLE__
        if ( kq_events_ptr_ ){
            delete [] kq_events_ptr_;
            kq_events_ptr_=nullptr;
        }
        if (kq_fd_ != -1) {
            close(kq_fd_);
            kq_fd_ = -1;
        }
#elif __linux__
        if (ep_events_){
            delete [] ep_events_;
            ep_events_=nullptr;
        }
        if (ep_fd_ != -1) {
            close(ep_fd_);
            ep_fd_ = -1;
        }
#endif
        if (listen_socket_ >= 0) {
            close(listen_socket_);
            listen_socket_ = -1;
        }
        // Remove only the file created by this server.
        // (it may belong to another running server if the bind failed)
        if(!bound_ipc_path_.empty()) {
            DBG_LOG("unlink :" << bound_ipc_path_);
            unlink(bound_ipc_path_.c_str());
            bound_ipc_path_.clear();
        }
        ClearClientCache();
        client_cnt_ = 0;
        if(listen_context_ptr_){
            ClearPendingSend(listen_context_ptr_);
            delete listen_context_ptr_ ;
            listen_context_ptr_=nullptr;
        }
        is_server_running_ = false;
    }

    //-------------------------------------------------------------------------
    // Remove a socket file left by a crashed server. A living server is not touched.
    void RemoveStaleIpcFile(const SOCKADDR_UN& addr) {
        SOCKET_T probe = socket(AF_UNIX, SOCK_STREAM, 0);
        if(probe < 0) {
            return;
        }
        if(SetSocketNonBlocking(probe) &&
           connect(probe, (const SOCKADDR*)&addr, sizeof(addr)) < 0 &&
           errno == ECONNREFUSED) {
            unlink(addr.sun_path);
        }
        close(probe);
    }

    //-------------------------------------------------------------------------
    bool AcceptNewClient() {
        while(true) {
            int client_fd = -1;
            if(sock_usage_ == SOCK_USAGE_IPC_SERVER) {
                SOCKADDR_UN client_addr ; 
                SOCKLEN_T client_addr_size = sizeof(client_addr);
                client_fd = accept(listen_socket_,
                                 (SOCKADDR*)&client_addr,
                             &client_addr_size );
            } else if ( sock_usage_ == SOCK_USAGE_TCP_SERVER ) {
                SOCKADDR_IN client_addr  ;
                SOCKLEN_T client_addr_size =sizeof(client_addr);
                client_fd = accept(listen_socket_,
                                 (SOCKADDR*)&client_addr,
                             &client_addr_size );
            }
            if (client_fd == -1) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    //all accept done...
                    break;
                } else if (errno == ECONNABORTED || errno == EINTR || errno == EPROTO) {
                    continue; // only this connection is affected
                } else if (errno == EMFILE || errno == ENFILE ||
                           errno == ENOBUFS || errno == ENOMEM) {
                    // Out of resources : keep serving the existing clients, retry later.
                    err_msg_ = "accept error [" + std::string(strerror(errno)) + "]";
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    break;
                } else {
                    err_msg_ = "accept error [" 
                        + std::string(strerror(errno)) + "]";
                    is_server_running_ = false;
                    return false;
                }
            }
            DisableSigPipe(client_fd);
            if(!SetSocketNonBlocking(client_fd)) {
                close(client_fd);
                continue;
            }
            Context* client_context_ptr = PopClientContextFromCache();
            if(client_context_ptr==nullptr) {
                close(client_fd);
                continue;
            }
            {//lock scope
                std::lock_guard<std::mutex> lock(client_context_ptr->ctx_lock);
                client_context_ptr->socket = client_fd;
                client_context_ptr->is_connected = true;
            }
            map_sock_ctx_.insert({client_fd, client_context_ptr});

#ifdef __APPLE__
            if(!ControlKq(client_context_ptr, EVFILT_READ, EV_ADD )){
#elif __linux__
            // AcceptNewClient
            if(!ControlEpoll(client_context_ptr, EPOLLIN, EPOLL_CTL_ADD)){
#endif
                map_sock_ctx_.erase(client_fd);
                PushClientContextToCache(client_context_ptr);
                close(client_fd);
                continue;
            }
            ++client_cnt_;
            connections_.Add(client_context_ptr);
            // 202501 fix 
            CallbackScope callback_scope(client_context_ptr);
            if(cb_on_client_connected_!=nullptr) {
                cb_on_client_connected_(client_context_ptr);
            } else {
                OnClientConnected(client_context_ptr);
            }
        }//while : accept
        return true;
    }

    //-------------------------------------------------------------------------
    void TerminateClient(Context* client_ctx, bool is_graceful=true) {
        {//lock scope
            // from now on SendData() of other threads fails
            std::lock_guard<std::mutex> lock(client_ctx->ctx_lock);
            client_ctx->is_connected = false;
        }
        client_cnt_--;
        // DBG_LOG(" socket : "<< client_ctx->socket 
        //  <<", connection closing ,graceful=" << (is_graceful ? "TRUE" : "FALSE"));

        if (!is_graceful) {
            // force the subsequent closesocket to be abortative.
            struct linger linger_struct ;
            linger_struct.l_onoff = 1;
            linger_struct.l_linger = 0;
            setsockopt(client_ctx->socket, SOL_SOCKET,
                  SO_LINGER, (char*)&linger_struct,
                   sizeof(linger_struct));
        }
#ifdef __APPLE__
        ControlKq(client_ctx, EVFILT_READ, EV_DELETE );
#elif __linux__
        // TerminateClient
        ControlEpoll(client_ctx,   EPOLLIN , EPOLL_CTL_DEL ); //just in case
#endif
        // The socket is closed after the callback :
        // the fd number must not be reused while the user is still referring to it.
        CallbackScope callback_scope(client_ctx);
        if (cb_on_client_disconnected_ != nullptr) {
            cb_on_client_disconnected_(client_ctx);
        } else {
            OnClientDisconnected(client_ctx);
        }
        SOCKET_T client_fd = client_ctx->socket;
        map_sock_ctx_.erase(client_fd);
        connections_.Remove(client_ctx);
        PushClientContextToCache(client_ctx);
        close(client_fd);
    }

    //-------------------------------------------------------------------------
    void ServerThreadRoutine() {
        server_thread_id_ = std::this_thread::get_id();
#ifdef __APPLE__
        struct timespec ts;
        ts.tv_sec  =0;
        ts.tv_nsec =100000000;
#endif
        while(is_need_server_run_) {
#ifdef __APPLE__
            int event_cnt = kevent(kq_fd_, NULL, 0, 
                                   kq_events_ptr_, max_event_,
                                   &ts);
            if (event_cnt < 0) {
                if (errno == EINTR) {
                    continue; // interrupted by a signal
                }
                err_msg_ = "kevent error [" + std::string(strerror(errno))+"]";
                is_server_running_ = false;
                return;
            }
#elif __linux__
            int event_cnt = epoll_wait(ep_fd_,
                                     ep_events_,
                                  max_event_,
                                    100 );
            if (event_cnt < 0) {
                if (errno == EINTR) {
                    continue; // interrupted by a signal
                }
                err_msg_ = "epoll wait error [" 
                     + std::string(strerror(errno)) + "]";
                is_server_running_ = false;
                return;
            }
#endif
            //DBG_LOG("--->> event count : " << event_cnt);
            for (int i = 0; i < event_cnt; i++) {
#ifdef __APPLE__
                if ((int)kq_events_ptr_[i].ident == listen_socket_) {
#elif __linux__
                if (((Context*)ep_events_[i].data.ptr)->socket == listen_socket_){
#endif
                    if(!AcceptNewClient()) {
                        ELOG(err_msg_);
                        is_server_running_ = false;
                        return;
                    }
                } else {
#ifdef __APPLE__
                    Context* ctx_ptr = (Context*)kq_events_ptr_[i].udata;
                    if (ctx_ptr->socket != (SOCKET_T)kq_events_ptr_[i].ident) {
                        // read, write are separate events in kqueue.
                        // already terminated by a former event of this loop.
                        continue;
                    }
                    // EV_EOF : unread data may still remain.
                    // -> RecvData returns false after all data has been read.
                    bool is_readable = (EVFILT_READ == kq_events_ptr_[i].filter);
                    bool is_writable = (EVFILT_WRITE == kq_events_ptr_[i].filter);
                    bool is_error    = (kq_events_ptr_[i].flags & EV_ERROR) ||
                                       (is_writable && (kq_events_ptr_[i].flags & EV_EOF));
#elif __linux__
                    Context* ctx_ptr = (Context*)ep_events_[i].data.ptr ;
                    bool is_readable = ep_events_[i].events & EPOLLIN;
                    bool is_writable = ep_events_[i].events & EPOLLOUT;
                    bool is_error    = !is_readable &&
                                       (ep_events_[i].events & (EPOLLERR | EPOLLHUP));
#endif
                    bool is_ok = !is_error;
                    if (is_ok && is_readable) {
                        //# recv #---------- ServerThreadRoutine
                        is_ok = RecvData(ctx_ptr);
                    }
                    if (is_ok && is_writable) {
                        is_ok = SendPendingData(ctx_ptr);
                    }
                    if (!is_ok) {
                        // only this client is closed. the server keeps running.
                        DBG_LOG("close ..");
                        TerminateClient(ctx_ptr); 
                    }
                }
            }
        } //while
        DBG_LOG("server thread exit");
        is_server_running_ = false;
    }

    //-------------------------------------------------------------------------
    void ServerThreadUdpRoutine() {
        server_thread_id_ = std::this_thread::get_id();
#ifdef __APPLE__
        struct timespec ts;
        ts.tv_sec  =0;
        ts.tv_nsec =100000000;
#endif
        if (cumbuffer::OP_RSLT_OK != 
            listen_context_ptr_->recv_buffer.Init(max_data_len_) ) {
            err_msg_  = "cumBuffer Init error : " +
                    std::string(listen_context_ptr_->recv_buffer.GetErrMsg());
            is_server_running_ = false;
            return ;
        }
        while(is_need_server_run_) {
#ifdef __APPLE__
            int event_cnt = kevent(kq_fd_, NULL, 0, kq_events_ptr_, max_event_, &ts);
            if (event_cnt < 0) {
                if (errno == EINTR) {
                    continue; // interrupted by a signal
                }
                err_msg_ = "kevent error ["  + std::string(strerror(errno)) + "]";
                is_server_running_ = false;
                return;
            }
#elif __linux__
            int event_cnt = epoll_wait(ep_fd_,
                                     ep_events_,
                                  max_event_,
                                    100 );
            if (event_cnt < 0) {
                if (errno == EINTR) {
                    continue; // interrupted by a signal
                }
                err_msg_ = "epoll wait error [" 
                     + std::string(strerror(errno)) + "]";
                is_server_running_ = false;
                return;
            }
#endif
            for (int i = 0; i < event_cnt; i++) {
#ifdef __APPLE__
                bool is_readable = (EVFILT_READ == kq_events_ptr_[i].filter);
                bool is_writable = (EVFILT_WRITE == kq_events_ptr_[i].filter);
#elif __linux__
                bool is_readable = ep_events_[i].events & EPOLLIN;
                bool is_writable = ep_events_[i].events & EPOLLOUT;
                if (ep_events_[i].events & EPOLLERR) {
                    int sock_err = 0; // clear the pending socket error
                    SOCKLEN_T err_len = sizeof(sock_err);
                    getsockopt(listen_socket_, SOL_SOCKET, SO_ERROR, &sock_err, &err_len);
                }
#endif
                if (is_readable && !RecvfromData(listen_context_ptr_)) {
                    ELOG(err_msg_);
                }
                if (is_writable && !SendPendingData(listen_context_ptr_)) {
                    ELOG(err_msg_);
                    is_server_running_ = false;
                    return; //error!
                }
            }
        }//while
        is_server_running_ = false;
    }

protected :
    size_t      max_event_ {0};
    std::string server_ip_ ;
    std::string server_ipc_socket_path_ ="";
    int         server_port_ {-1};

    //-------------------------------------------------------------------------
    bool RunServer() {
        if(is_server_running_ || server_thread_id_ == std::this_thread::get_id()) {
            err_msg_ = "error [server is already running]";
            return false;
        }
        StopServer(); // release the resources of a former run
        if(!StartServer()) {
            ClearServer();
            return false;
        }
        return true;
    }

private:
    //-------------------------------------------------------------------------
    bool StartServer() {
        if( sock_usage_ == SOCK_USAGE_IPC_SERVER ) {
            listen_socket_ = socket(AF_UNIX,SOCK_STREAM,0) ;
        } else if ( sock_usage_ == SOCK_USAGE_TCP_SERVER ) {
            listen_socket_ = socket(AF_INET,SOCK_STREAM,0) ;
        } else if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
            listen_socket_ = socket(AF_INET,SOCK_DGRAM,0) ;
        }
        if( listen_socket_ < 0 ) {
            err_msg_ = "init error [" + std::string(strerror(errno)) + "]";
            return false;
        }   
        if(!SetSocketNonBlocking (listen_socket_)) {
            return  false;
        }
        int opt_on=1;
        int result = -1;
        if (setsockopt(listen_socket_,SOL_SOCKET,
                  SO_REUSEADDR,&opt_on,sizeof(opt_on))==-1) {
            err_msg_ = "setsockopt SO_REUSEADDR error ["  +
                        std::string(strerror(errno)) + "]";
            return false;
        }
        if (setsockopt(listen_socket_,SOL_SOCKET,
                  SO_KEEPALIVE, &opt_on, sizeof(opt_on))==-1) {
            err_msg_ = "setsockopt SO_KEEPALIVE error ["  +
                        std::string(strerror(errno)) + "]";
            return false;
        }
        if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
            if(!SetSockoptSndRcvBufUdp(listen_socket_)) {
                return false;
            }
        }

        if ( sock_usage_ == SOCK_USAGE_IPC_SERVER ) {
            SOCKADDR_UN ipc_server_addr ;
            if(!BuildUnixAddr(server_ipc_socket_path_, &ipc_server_addr)) {
                err_msg_ = "ipc socket path is empty or too long";
                return false;
            }
            RemoveStaleIpcFile(ipc_server_addr);

            result = bind(listen_socket_,
                        (SOCKADDR*)&ipc_server_addr,
                         sizeof(ipc_server_addr)) ;
            if(result == 0) {
                bound_ipc_path_ = server_ipc_socket_path_;
            }

        } else if (sock_usage_ == SOCK_USAGE_TCP_SERVER || 
                   sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
            if(!IsValidIp(server_ip_)) {
                err_msg_ = "invalid ip address [" + server_ip_ + "]";
                return false;
            }
            SOCKADDR_IN    server_addr  ;
            memset((void *)&server_addr,0x00,sizeof(server_addr)) ;
            server_addr.sin_family      = AF_INET ;
            server_addr.sin_addr.s_addr = inet_addr(server_ip_.c_str()) ;
            server_addr.sin_port = htons(server_port_);

            result = bind(listen_socket_,
                        (SOCKADDR*)&server_addr,
                         sizeof(server_addr)) ;
        }

        if ( result < 0 ) {
            err_msg_ = "bind error ["+ std::string(strerror(errno))+"]";
            if ( sock_usage_ == SOCK_USAGE_IPC_SERVER ) {
                ELOG(server_ipc_socket_path_.c_str());
            }
            return false ;
        }
        if (sock_usage_ == SOCK_USAGE_IPC_SERVER || 
            sock_usage_ == SOCK_USAGE_TCP_SERVER ) {
            result = listen(listen_socket_,SOMAXCONN) ;
            if ( result < 0 ) {
                err_msg_ = "listen error ["+std::string(strerror(errno))+"]";
                return false ;
            }
        }
        struct sigaction act;
        act.sa_handler = SIG_IGN;
        sigemptyset( &act.sa_mask );
        act.sa_flags = 0;
        sigaction( SIGPIPE, &act, NULL );
#if defined __APPLE__ || defined __linux__ 
        listen_context_ptr_ = new (std::nothrow) Context();
        if(!listen_context_ptr_) {
            err_msg_ = "Context alloc failed !";
            return false;
        }
        listen_context_ptr_->socket = listen_socket_;
        listen_context_ptr_->is_connected = true;
#endif
#ifdef __APPLE__
        kq_fd_ = kqueue();
        if (kq_fd_ == -1) {
            err_msg_ = "kqueue error ["  + std::string(strerror(errno)) + "]";
            return false;
        }
        if(!ControlKq(listen_context_ptr_, EVFILT_READ, EV_ADD )) {
            return false;
        }
#elif __linux__
        ep_fd_ = epoll_create1(0);
        if (ep_fd_ == -1) {
            err_msg_ = "epoll create error ["+ std::string(strerror(errno))+"]";
            return false;
        }
        // RunServer
        if(!ControlEpoll (listen_context_ptr_, EPOLLIN , EPOLL_CTL_ADD)){
            return false;
        }
#endif
        is_need_server_run_ = true;
        is_server_running_  = true;
#ifdef __APPLE__
        kq_events_ptr_ = new struct kevent[max_event_];
        memset(kq_events_ptr_, 0x00, sizeof(struct kevent) * max_event_);
#elif __linux__
        ep_events_ = new struct epoll_event[max_event_];
        memset(ep_events_, 0x00, sizeof(struct epoll_event) * max_event_);
#endif
        if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
            server_thread_ = std::thread(&ASockServerBase::ServerThreadUdpRoutine, this);
        } else {
            server_thread_ = std::thread(&ASockServerBase::ServerThreadRoutine, this);
        }
        return true;
    }
};
} //namespace
#endif
