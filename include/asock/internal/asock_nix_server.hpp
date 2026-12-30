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
#include <vector>
#include <system_error>
#include <signal.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif
#include "asock_nix_base.hpp"

////////////////////////////////////////////////////////////////////////////////
namespace asock {

/// The functions that all servers have. Use one of the derived classes.
class ASockServerBase : public ASockNixBase{
public :
    /// Stops the server.
    /// In case of inheritance usage, call StopServer() before your object is destroyed : your
    /// overrides are already gone when this is executed.
    virtual ~ASockServerBase() {
        StopServer();
    }

    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for new clients.
    /// It is invoked instead of OnClientConnected(), see there for the details.
    /// Call this before running the server.
    /// @return false if cb is null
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
    /// Composition usage : sets the callback for closed connections.
    /// It is invoked instead of OnClientDisconnected(), see there for the details.
    /// Call this before running the server.
    /// @return false if cb is null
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
    /// Sends one packet to a client, from anywhere.
    /// TCP, TLS, IPC only. Can be called by any thread at any time while this object exists.
    /// The data never goes to another client.
    /// @param connection_id  Context::connection_id, read it within a callback
    /// @param data_ptr       your data, it is copied if necessary
    /// @param len            length of your data, without the header
    /// @return false if that connection is closed, and in the same cases as SendData()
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
    /// Sends a file to a client, from anywhere.
    /// TCP, TLS, IPC only. Can be called by any thread at any time while this object exists.
    /// Opens the file and returns : it is sent later, piece by piece, by the server threads. The
    /// result is given to OnFileSent(). Do not change the file before that.
    /// Several files are sent one after another. Packets can be sent meanwhile, they go between
    /// the pieces : a packet that you send after this call may arrive before the file.
    /// Every file stays open until it was sent, so do not add thousands of them at once.
    /// The client decides in OnFileOffered() if it wants the file.
    /// @param connection_id  Context::connection_id, read it within a callback
    /// @param path           the client gets only the name of the file, without folders.
    ///                       Windows : UTF-8
    /// @return false if that connection is closed, or if the file can not be opened
    bool SendFileById(uint64_t connection_id, const std::string& path) {
        if (is_raw_mode_) {
            err_msg_ = "send error [raw mode can not send files]";
            return false;
        }
        const std::shared_ptr<OutgoingFile> file = OpenFileToSend(path);
        if (file == nullptr) {
            return false;
        }
        std::unique_lock<std::mutex> ctx_guard;
        Context* ctx_ptr = connections_.FindAndLock(connection_id, ctx_guard);
        if (ctx_ptr == nullptr) {
            err_msg_ = "send error [not connected]";
            return false;
        }
        return AddFileToSend(ctx_ptr, file);
    }

    //-------------------------------------------------------------------------
    /// How much memory does the data use that waits to be sent to this client?
    /// See SetMaxPendingSendSize(). Can be called by any thread.
    /// @param      connection_id  Context::connection_id
    /// @param[out] pending_size   bytes. 0 : everything was given to the system
    /// @return false if that connection is closed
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
    /// Closes the connection of a client.
    /// TCP, TLS, IPC only. Can be called by any thread at any time while this object exists.
    /// Requests to close that connection and returns without waiting. The server thread
    /// closes it, as soon as a running callback of this connection has returned, and
    /// invokes the disconnected callback. From now on, SendData() fails and no more
    /// packets of this client are given to you.
    /// Data that is still waiting to be sent is dropped, see GetPendingSendSizeById().
    /// @param connection_id  Context::connection_id
    /// @return false if that connection is already closed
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
    /// Closes the connection of a client after everything was sent that is waiting, for example
    /// after the last answer of a protocol like HTTP.
    /// TCP, TLS, IPC only. Can be called by any thread at any time while this object exists.
    /// Returns without waiting. From now on, SendData() fails and no more data of this client is
    /// given to you. Files that are not completely sent or received yet are given up.
    /// If the client closes the connection before it has received everything, the rest is dropped.
    /// The disconnected callback is invoked when the client has closed the connection too, or if
    /// it does not do that within 10 seconds after everything was given to the system.
    /// There is no time limit for a client that receives slowly : call DisconnectById() if it
    /// takes too long, see GetPendingSendSizeById().
    /// @param connection_id  Context::connection_id
    /// @return false if that connection is already closed
    bool DisconnectAfterSendById(uint64_t connection_id) {
        std::unique_lock<std::mutex> ctx_guard;
        Context* ctx_ptr = connections_.FindAndLock(connection_id, ctx_guard);
        if (ctx_ptr == nullptr || !ctx_ptr->is_connected) {
            err_msg_ = "error [not connected]";
            return false;
        }
        if (ctx_ptr->is_disconnect_requested || ctx_ptr->is_disconnect_after_send) {
            return true;
        }
        return RequestDisconnectAfterSend(ctx_ptr);
    }

    //-------------------------------------------------------------------------
    /// How many threads handle the clients?
    /// If this is not called, or without an argument : the number of cpu cores.
    /// The receive callbacks of one client are never invoked at the same time.
    /// With more than 1, the callbacks of different clients are invoked at the same time :
    /// protect the data that they share (std::mutex, std::atomic).
    /// With 1, all callbacks of this server are invoked one after another.
    /// UDP : they always are, whatever is set here.
    /// Call this before running the server.
    /// @return false if the server is running, or if thread_cnt is 0
    bool SetServerThreadCount(size_t thread_cnt = GetCpuCoreCount()) {
        if(is_server_running_ || IsServerThread()) {
            err_msg_ = "error [server is already running]";
            return false;
        }
        if(thread_cnt == 0) {
            err_msg_ = "thread count is invalid";
            return false;
        }
        server_thread_cnt_ = thread_cnt;
        return true;
    }

    //-------------------------------------------------------------------------
    /// Is the server running?
    /// It also becomes false if the server had to stop because of an error, see OnError().
    bool  IsServerRunning(){
        return is_server_running_;
    }

    //-------------------------------------------------------------------------
    /// Closes all connections and waits for all threads to terminate.
    /// The disconnected callback is not invoked. The server can be run again afterwards.
    /// If this is called within a callback (= server thread), it does not wait : the server stops
    /// after the callbacks have returned, and the rest is released by the next StopServer() call
    /// or by the destructor.
    void  StopServer() {
        is_need_server_run_ = false;
        if(IsServerThread()) {
            return;
        }
        std::lock_guard<std::mutex> lock(stop_lock_);
        for (size_t i = 0; i < server_threads_.size(); i++) {
            server_threads_[i].join();
        }
        server_threads_.clear();
        ClearServer();
    }
    //-------------------------------------------------------------------------
    /// The max_event that was given when the server was run.
    size_t GetMaxEventCount(){
        return max_event_ ;
    }
    //-------------------------------------------------------------------------
    /// The number of connected clients. Always 0 for UDP.
    /// TLS, WebSocket : without the ones whose handshake is not completed.
    int GetCountOfClients(){
        return client_cnt_;
    }
    //-------------------------------------------------------------------------
    /// Changes an option of one connection, see SetSocketOption(). Can be called by any thread.
    /// Example : SetSocketOptionById(id, IPPROTO_TCP, TCP_NODELAY, true)
    /// @param connection_id  Context::connection_id
    /// @param level          for example SOL_SOCKET or IPPROTO_TCP
    /// @param name           for example SO_RCVBUF
    /// @param value          an int, a bool, or the struct that the system expects
    /// @return false if that connection is closed, or if the system refuses it. UDP servers have
    ///         no connections
    template <typename T>
    bool SetSocketOptionById(uint64_t connection_id, int level, int name, const T& value) {
        std::unique_lock<std::mutex> ctx_guard;
        Context* ctx_ptr = connections_.FindAndLock(connection_id, ctx_guard);
        if (ctx_ptr == nullptr || !ctx_ptr->is_connected) {
            err_msg_ = "error [not connected]";
            return false;
        }
        return ApplySocketOptions(ctx_ptr->socket,
                                  {SocketOption(level, name, ToOptionValue(value))});
    }
    //-------------------------------------------------------------------------
    /// Reads an option of one connection. Can be called by any thread.
    /// Options that are on or off : use a bool. As an int, it is not 1 on every system.
    /// @param connection_id  Context::connection_id
    /// @param level          for example SOL_SOCKET or IPPROTO_TCP
    /// @param name           for example SO_RCVBUF
    /// @param[out] value     an int, a bool, or the struct that the system uses for this option
    /// @return false if that connection is closed, or if the system refuses it. UDP servers have
    ///         no connections
    template <typename T>
    bool GetSocketOptionById(uint64_t connection_id, int level, int name, T* value) {
        std::unique_lock<std::mutex> ctx_guard;
        Context* ctx_ptr = connections_.FindAndLock(connection_id, ctx_guard);
        if (ctx_ptr == nullptr || !ctx_ptr->is_connected) {
            err_msg_ = "error [not connected]";
            return false;
        }
        if (!GetOption(ctx_ptr->socket, level, name, value)) {
            err_msg_ = "getsockopt error [" + std::string(strerror(errno)) + "]";
            return false;
        }
        return true;
    }
    //-------------------------------------------------------------------------
    /// The ip address and the port of a client, for example "192.168.0.5" or "2001:db8::5".
    /// Use this within the callbacks of this connection, also when it is already closed.
    /// @param ctx_ptr  the Context that the callback was given
    /// @param ip       gets the address. IPv4 clients of an IPv6 server : without "::ffff:"
    /// @param port     gets the port, may be nullptr
    /// @return false for IPC : its clients have no address
    bool GetClientAddress(Context* ctx_ptr, std::string* ip, int* port = nullptr) {
        if (!GetAddressText(ctx_ptr->client_addr, ip, port)) {
            err_msg_ = "error [the client has no ip address]";
            return false;
        }
        return true;
    }

private:
    /// @cond INTERNAL
    struct NewClient {
        SOCKET_T      fd;
        SocketAddress addr;
    };
    // What one server thread works with. A client belongs to one ServerLoop until it is
    // disconnected.
    struct ServerLoop {
        std::mutex            lock ;
        std::vector<NewClient> new_clients ; // accepted by other threads, needs lock
#ifdef __linux__
        int     ep_fd   {-1}; // the listening socket and the clients of this thread
        int     wake_fd {-1};  // signaled if new_clients is not empty
        Context wake_ctx ; // represents wake_fd in the events
        std::vector<struct epoll_event> events ; // max_event_ elements : result of epoll_wait
#else
        int     kq_fd   {-1}; // the listening socket and the clients of this thread
        std::vector<struct kevent> events ; // max_event_ elements : result of kevent
#endif
        ServerLoop() {}
        // Clients in new_clients have no Context yet : nobody else closes them.
        ~ServerLoop() {
            for (const NewClient& new_client : new_clients) {
                close(new_client.fd);
            }
#ifdef __linux__
            if (wake_fd != -1) {
                close(wake_fd);
            }
            if (ep_fd != -1) {
                close(ep_fd);
            }
#else
            if (kq_fd != -1) {
                close(kq_fd);
            }
#endif
        }
        ServerLoop(const ServerLoop&) = delete;
        ServerLoop& operator=(const ServerLoop&) = delete;
    };
    size_t              server_thread_cnt_ {GetCpuCoreCount()}; // see SetServerThreadCount()
    std::vector<std::unique_ptr<ServerLoop>> loops_ ; // one for each server thread
    std::atomic<size_t> next_loop_ {0}; // the next client goes to this one, modulo the count
    std::atomic<size_t> running_thread_cnt_ {0}; // the last thread resets is_server_running_
    std::mutex          map_lock_ ; // for map_sock_ctx_, while the server is running
    // see GetCountOfClients()
    std::atomic<int>  client_cnt_ {0};
    SOCKET_T          listen_socket_ {-1}; // UDP : the socket for receiving and sending
    std::vector<std::thread> server_threads_ ; // one for each element of loops_
    std::mutex        stop_lock_ ; // several threads may call StopServer() at once
    ConnectionTable   connections_ ; // for the functions that need a connection_id
    TlsHandshakeTable tls_handshakes_ ; // TLS, WebSocket : the user does not know these yet
    TlsHandshakeTable closing_clients_ ; // everything was sent, see DisconnectAfterSendById()
    std::string       bound_ipc_path_ ; // the socket file that this server created
    std::atomic<bool> is_need_server_run_ {true}; // false : the server threads must end
    // Out of resources : it is tried again and again, but the user is told only once.
    std::atomic<bool> is_accept_error_reported_ {false};
#if defined __APPLE__ || defined __linux__
    Context*  listen_context_ptr_ {nullptr}; // for listen_socket_

    // nullptr : OnClientConnected(), OnClientDisconnected() are invoked instead.
    std::function<void(Context*)> cb_on_client_connected_ {nullptr};
    std::function<void(Context*)> cb_on_client_disconnected_ {nullptr};
    /// @endcond
    /// Inheritance usage : override this to be notified of new clients.
    /// TCP, TLS, IPC only. Invoked before the first packet of this client, for TLS and WebSocket
    /// after the handshake is completed. You can already send with SendData(). To send later, keep
    /// Context::connection_id.
    virtual void OnClientConnected(Context*) {};
    /// Inheritance usage : override this to be notified of closed connections.
    /// TCP, TLS, IPC only. Invoked once, whoever closed the connection, but not by StopServer().
    /// Sending fails already. The Context is used for another client afterwards : forget it.
    virtual void OnClientDisconnected(Context*) {};
    /// @cond INTERNAL
#endif

    //-------------------------------------------------------------------------
    // Is the caller one of the threads of this server? (= called within a callback)
    bool IsServerThread() {
        return CurrentServer() == this;
    }
    // The server that this thread belongs to. nullptr : not a thread of a server
    static ASockServerBase*& CurrentServer() {
        static thread_local ASockServerBase* current_server = nullptr;
        return current_server;
    }

    //-------------------------------------------------------------------------
    // The server threads must not be running.
    // Closes everything and releases the memory.
    void ClearServer(){
        // Other threads may still be sending : they fail from now on.
        for (auto& p : map_sock_ctx_) {
            connections_.Remove(p.second);
            std::lock_guard<std::mutex> lock(p.second->ctx_lock);
            p.second->is_connected = false;
        }
        loops_.clear();
        if (listen_socket_ >= 0) {
            close(listen_socket_);
            listen_socket_ = -1;
        }
        // Remove only the file created by this server.
        // (it may belong to another running server if the bind failed)
        if(!bound_ipc_path_.empty()) {
            ASOCK_DBG_LOG("unlink :" << bound_ipc_path_);
            unlink(bound_ipc_path_.c_str());
            bound_ipc_path_.clear();
        }
        tls_handshakes_.Clear();
        closing_clients_.Clear();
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
    // Accepts all clients that are waiting. loop : the one of the calling thread
    // returns false if the server can not accept any more
    bool AcceptNewClient(ServerLoop* loop) {
        while(true) {
            int client_fd = -1;
            NewClient new_client = {};
            if(sock_usage_ == SOCK_USAGE_IPC_SERVER) {
                SOCKADDR_UN client_addr ; 
                SOCKLEN_T client_addr_size = sizeof(client_addr);
                client_fd = accept(listen_socket_,
                                 (SOCKADDR*)&client_addr,
                             &client_addr_size );
            } else if ( sock_usage_ == SOCK_USAGE_TCP_SERVER ) {
                SOCKLEN_T client_addr_size =sizeof(new_client.addr);
                client_fd = accept(listen_socket_,
                                 (SOCKADDR*)&new_client.addr,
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
                    const std::string err_msg =
                        "accept error [" + std::string(strerror(errno)) + "]";
                    if(!is_accept_error_reported_.exchange(true)) {
                        ReportError(ASOCK_WHERE, err_msg);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    break;
                } else {
                    err_msg_ = "accept error [" 
                        + std::string(strerror(errno)) + "]";
                    return false;
                }
            }
            is_accept_error_reported_ = false;
            // The clients are distributed evenly, whichever thread accepts them.
            ServerLoop* target = loops_[next_loop_++ % loops_.size()].get();
            new_client.fd = client_fd;
            if(target == loop) {
                AddNewClient(new_client, loop);
            } else {
                HandOverClient(new_client, target);
            }
        }//while : accept
        return true;
    }

    //-------------------------------------------------------------------------
    // Another thread will handle this client.
    void HandOverClient(const NewClient& new_client, ServerLoop* target) {
        std::unique_lock<std::mutex> lock(target->lock);
        target->new_clients.push_back(new_client);
#ifdef __linux__
        const uint64_t one = 1;
        if(write(target->wake_fd, &one, sizeof(one)) < 0) {
            const std::string err_msg =
                "eventfd write error [" + std::string(strerror(errno)) + "]";
            lock.unlock();
            ReportError(ASOCK_WHERE, err_msg);
        }
#else
        struct kevent wake_event;
        EV_SET(&wake_event, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
        if(kevent(target->kq_fd, &wake_event, 1, NULL, 0, NULL) == -1) {
            const std::string err_msg = "kevent error [" + std::string(strerror(errno)) + "]";
            lock.unlock();
            ReportError(ASOCK_WHERE, err_msg);
        }
#endif
    }

    //-------------------------------------------------------------------------
    // Clients that were accepted by other threads
    void AddHandedOverClients(ServerLoop* loop) {
        std::vector<NewClient> new_clients;
        {//lock scope
            std::lock_guard<std::mutex> lock(loop->lock);
#ifdef __linux__
            uint64_t wake_cnt = 0;
            if(read(loop->wake_fd, &wake_cnt, sizeof(wake_cnt)) < 0) {
                ASOCK_DBG_LOG("eventfd read error");
            }
#endif
            new_clients.swap(loop->new_clients);
        }
        for (const NewClient& new_client : new_clients) {
            AddNewClient(new_client, loop);
        }
    }

    //-------------------------------------------------------------------------
    // The calling thread handles this client from now on.
    // If it fails, only this client is closed.
    void AddNewClient(const NewClient& new_client, ServerLoop* loop) {
        const SOCKET_T client_fd = new_client.fd;
        ErrMsgRecorder recorder; // the reason if it fails
        DisableSigPipe(client_fd);
        if(!SetSocketNonBlocking(client_fd)) {
            close(client_fd);
            ReportWarning(ASOCK_WHERE, "client is not accepted : " + recorder.GetMsg());
            return;
        }
#ifdef __APPLE__
        // It does not take over every option of the listening socket : TCP_KEEPALIVE is missing.
        const bool is_option_missing = true;
#else
        // On linux, it does not take over the options of the listening socket.
        const bool is_option_missing = sock_usage_ == SOCK_USAGE_IPC_SERVER;
#endif
        if(is_option_missing) {
            // They are valid : it can fail only if the client is gone already.
            ApplySocketOptions(client_fd, socket_options_);
        }
        Context* client_context_ptr = PopClientContextFromCache();
        if(client_context_ptr==nullptr) {
            close(client_fd);
            ReportError(ASOCK_WHERE, "client is not accepted : " + recorder.GetMsg());
            return;
        }
        bool is_ok = false;
        {//lock scope
            std::lock_guard<std::mutex> lock(client_context_ptr->ctx_lock);
            client_context_ptr->socket = client_fd;
            client_context_ptr->client_addr = new_client.addr;
#ifdef __linux__
            client_context_ptr->ep_fd = loop->ep_fd;
#else
            client_context_ptr->kq_fd = loop->kq_fd;
#endif
            client_context_ptr->is_connected = true;
            is_ok = CreateTlsSession(&client_context_ptr->tls);
            client_context_ptr->is_tls_handshaking = client_context_ptr->tls != nullptr;
            client_context_ptr->is_ws_handshaking = is_websocket_;
        }
        if(!is_ok) {
            PushClientContextToCache(client_context_ptr);
            close(client_fd);
            ReportError(ASOCK_WHERE, "client is not accepted : " + recorder.GetMsg());
            return;
        }
        {//lock scope
            std::lock_guard<std::mutex> lock(map_lock_);
            map_sock_ctx_.insert({client_fd, client_context_ptr});
        }

#ifdef __APPLE__
        if(!ControlKq(client_context_ptr, EVFILT_READ, EV_ADD )){
#elif __linux__
        // AddNewClient
        if(!ControlEpoll(client_context_ptr, EPOLLIN, EPOLL_CTL_ADD)){
#endif
            {//lock scope
                std::lock_guard<std::mutex> lock(map_lock_);
                map_sock_ctx_.erase(client_fd);
            }
            PushClientContextToCache(client_context_ptr);
            close(client_fd);
            ReportWarning(ASOCK_WHERE, "client is not accepted : " + recorder.GetMsg());
            return;
        }
        if(client_context_ptr->IsHandshaking()) {
            tls_handshakes_.Add(client_context_ptr, tls_handshake_timeout_secs_);
            return; // see OnTlsHandshakeCompleted()
        }
        NotifyClientConnected(client_context_ptr);
    }

    //-------------------------------------------------------------------------
    // Invoked by the thread that handles this client.
    void OnTlsHandshakeCompleted(Context* client_context_ptr) override {
        tls_handshakes_.Remove(client_context_ptr);
        if(client_context_ptr->is_ws_handshaking) {
            tls_handshakes_.Add(client_context_ptr, tls_handshake_timeout_secs_);
            return; // see CompleteWebSocketHandshake()
        }
        NotifyClientConnected(client_context_ptr);
    }

    //-------------------------------------------------------------------------
    // From now on the user knows this client : it has a connection_id.
    void NotifyClientConnected(Context* client_context_ptr) {
        ++client_cnt_;
        connections_.Add(client_context_ptr);
        // 202501 fix 
        CallbackScope callback_scope(client_context_ptr);
        if(cb_on_client_connected_!=nullptr) {
            cb_on_client_connected_(client_context_ptr);
        } else {
            OnClientConnected(client_context_ptr);
        }
    }

    //-------------------------------------------------------------------------
    // Only the thread that handles this client may call this. ctx_lock must not be held.
    // After DisconnectAfterSendById(), and if nothing is waiting any more : tells the peer that no
    // more data follows. The connection is closed when the peer closes it, or after some time.
    void CloseIfAllSent(Context* client_ctx) {
        {//lock scope
            std::lock_guard<std::mutex> lock(client_ctx->ctx_lock);
            if (!client_ctx->is_disconnect_after_send || client_ctx->is_write_closed ||
                client_ctx->is_disconnect_requested || client_ctx->pending_send_size != 0) {
                return;
            }
            client_ctx->is_write_closed = true;
            // Otherwise the event for writing would arrive again and again.
#ifdef __APPLE__
            // EV_DELETE would report an error if SendPendingData() has deleted the event already.
            ControlKq(client_ctx, EVFILT_WRITE, EV_ADD|EV_DISABLE );
#elif __linux__
            ControlEpoll (client_ctx, EPOLLIN, EPOLL_CTL_MOD);
#endif
            CloseTls(client_ctx);
            shutdown(client_ctx->socket, SHUT_WR);
        }
        closing_clients_.Add(client_ctx, close_timeout_secs_);
    }

    //-------------------------------------------------------------------------
    // Closes the connection and invokes the disconnected callback. Only the thread that handles
    // this client may call this. The Context must not be used afterwards.
    // is_graceful false : the peer gets an error (RST) instead of a normal end.
    void TerminateClient(Context* client_ctx, bool is_graceful=true) {
        {//lock scope
            // from now on SendData() of other threads fails
            std::lock_guard<std::mutex> lock(client_ctx->ctx_lock);
            client_ctx->is_connected = false;
        }
        // The user does not know this connection if the handshake was not completed.
        const bool is_notified = !client_ctx->IsHandshaking();
        if (is_notified) {
            client_cnt_--;
        } else {
            tls_handshakes_.Remove(client_ctx);
        }
        if (client_ctx->is_write_closed) {
            closing_clients_.Remove(client_ctx);
        }
        // ASOCK_DBG_LOG(" socket : "<< client_ctx->socket 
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
        ReportCloseReason(client_ctx);
        if (is_notified) {
            FailFiles(client_ctx);
        }
        if (!is_notified) {
            ASOCK_DBG_LOG("handshake was not completed");
        } else if (cb_on_client_disconnected_ != nullptr) {
            cb_on_client_disconnected_(client_ctx);
        } else {
            OnClientDisconnected(client_ctx);
        }
        client_ctx->user_data.reset();
        SOCKET_T client_fd = client_ctx->socket;
        {//lock scope
            std::lock_guard<std::mutex> lock(map_lock_);
            map_sock_ctx_.erase(client_fd);
        }
        connections_.Remove(client_ctx);
        PushClientContextToCache(client_ctx);
        close(client_fd);
    }

    //-------------------------------------------------------------------------
    // A server thread starts and ends here.
    void ServerThreadMain(ServerLoop* loop) {
        CurrentServer() = this;
        if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
            ServerThreadUdpRoutine(loop);
        } else {
            ServerThreadRoutine(loop);
        }
        is_need_server_run_ = false; // if this one failed, the others stop too
        if (--running_thread_cnt_ == 0) {
            is_server_running_ = false;
        }
    }

    //-------------------------------------------------------------------------
    // The calling thread can not go on, so all threads of this server end : see ServerThreadMain().
    void ReportServerStopped(const std::string& where, const std::string& err_msg) {
        // Only one thread tells it. false : StopServer() was called, or another thread was faster.
        if (is_need_server_run_.exchange(false)) {
            ReportError(where, "the server has stopped : " + err_msg);
        }
    }

    //-------------------------------------------------------------------------
    // TCP, IPC : handles the events until the server is stopped. It wakes up at least every
    // 100 ms to check that, and to disconnect clients that do not complete the handshake.
    void ServerThreadRoutine(ServerLoop* loop) {
#ifdef __APPLE__
        struct timespec ts;
        ts.tv_sec  =0;
        ts.tv_nsec =100000000;
#endif
        while(is_need_server_run_) {
#ifdef __APPLE__
            struct kevent* kq_events = loop->events.data();
            int event_cnt = kevent(loop->kq_fd, NULL, 0, 
                                   kq_events, (int)loop->events.size(),
                                   &ts);
            if (event_cnt < 0) {
                if (errno == EINTR) {
                    continue; // interrupted by a signal
                }
                ReportServerStopped(ASOCK_WHERE,
                                    "kevent error [" + std::string(strerror(errno))+"]");
                return;
            }
#elif __linux__
            struct epoll_event* ep_events = loop->events.data();
            int event_cnt = epoll_wait(loop->ep_fd,
                                     ep_events,
                                  (int)loop->events.size(),
                                    100 );
            if (event_cnt < 0) {
                if (errno == EINTR) {
                    continue; // interrupted by a signal
                }
                ReportServerStopped(ASOCK_WHERE,
                                    "epoll wait error [" + std::string(strerror(errno)) + "]");
                return;
            }
#endif
            //ASOCK_DBG_LOG("--->> event count : " << event_cnt);
            const auto disconnect = [](Context* ctx_ptr) {
                std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
                shutdown(ctx_ptr->socket, SHUT_RDWR); // wakes up the thread that handles it
            };
            tls_handshakes_.DisconnectExpired([this, &disconnect](Context* ctx_ptr) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE, "handshake error [not completed in time]");
                disconnect(ctx_ptr);
            });
            closing_clients_.DisconnectExpired(disconnect);
            for (int i = 0; i < event_cnt; i++) {
#ifdef __APPLE__
                if (kq_events[i].filter == EVFILT_USER) {
                    AddHandedOverClients(loop);
                    continue;
                }
                if ((int)kq_events[i].ident == listen_socket_) {
#elif __linux__
                if (ep_events[i].data.ptr == &loop->wake_ctx) {
                    AddHandedOverClients(loop);
                    continue;
                }
                if (((Context*)ep_events[i].data.ptr)->socket == listen_socket_){
#endif
                    ErrMsgRecorder recorder;
                    if(!AcceptNewClient(loop)) {
                        ReportServerStopped(ASOCK_WHERE, recorder.GetMsg());
                        return;
                    }
                } else {
#ifdef __APPLE__
                    Context* ctx_ptr = (Context*)kq_events[i].udata;
                    if (ctx_ptr == nullptr) {
                        // read, write are separate events in kqueue.
                        // already terminated by a former event of this loop.
                        continue;
                    }
                    // EV_EOF : unread data may still remain.
                    // -> RecvData returns false after all data has been read.
                    bool is_readable = (EVFILT_READ == kq_events[i].filter);
                    bool is_writable = (EVFILT_WRITE == kq_events[i].filter);
                    bool is_error    = (kq_events[i].flags & EV_ERROR) ||
                                       (is_writable && (kq_events[i].flags & EV_EOF));
#elif __linux__
                    Context* ctx_ptr = (Context*)ep_events[i].data.ptr ;
                    bool is_readable = ep_events[i].events & EPOLLIN;
                    bool is_writable = ep_events[i].events & EPOLLOUT;
                    bool is_error    = !is_readable &&
                                       (ep_events[i].events & (EPOLLERR | EPOLLHUP));
#endif
                    bool is_ok = !is_error;
                    if (is_ok && is_readable) {
                        //# recv #---------- ServerThreadRoutine
                        is_ok = RecvData(ctx_ptr);
                    }
                    if (is_ok && is_writable) {
                        is_ok = HandleWritable(ctx_ptr);
                        if (is_ok) {
                            CloseIfAllSent(ctx_ptr);
                        }
                    }
                    if (!is_ok) {
                        // only this client is closed. the server keeps running.
                        ASOCK_DBG_LOG("close ..");
                        TerminateClient(ctx_ptr); 
#ifdef __APPLE__
                        // Another thread may already use this Context for a new client.
                        for (int k = i + 1; k < event_cnt; k++) {
                            if (kq_events[k].udata == ctx_ptr) {
                                kq_events[k].udata = nullptr;
                            }
                        }
#endif
                    }
                }
            }
        } //while
        ASOCK_DBG_LOG("server thread exit");
    }

    //-------------------------------------------------------------------------
    // UDP only. After that many datagrams, the server looks for other events.
    static const size_t MAX_RECV_DATAGRAMS = 32;

    //-------------------------------------------------------------------------
    // UDP : the same for the only socket. There are no connections, one thread handles everything.
    void ServerThreadUdpRoutine(ServerLoop* loop) {
#ifdef __APPLE__
        struct timespec ts;
        ts.tv_sec  =0;
        ts.tv_nsec =100000000;
#endif
        if (cumbuffer::OP_RSLT_OK != 
            listen_context_ptr_->recv_buffer.Init(max_data_len_) ) {
            ReportServerStopped(ASOCK_WHERE, "cumBuffer Init error : " +
                    std::string(listen_context_ptr_->recv_buffer.GetErrMsg()));
            return ;
        }
        while(is_need_server_run_) {
#ifdef __APPLE__
            struct kevent* kq_events = loop->events.data();
            int event_cnt = kevent(loop->kq_fd, NULL, 0, kq_events,
                                   (int)loop->events.size(), &ts);
            if (event_cnt < 0) {
                if (errno == EINTR) {
                    continue; // interrupted by a signal
                }
                ReportServerStopped(ASOCK_WHERE,
                                    "kevent error ["  + std::string(strerror(errno)) + "]");
                return;
            }
#elif __linux__
            struct epoll_event* ep_events = loop->events.data();
            int event_cnt = epoll_wait(loop->ep_fd,
                                     ep_events,
                                  (int)loop->events.size(),
                                    100 );
            if (event_cnt < 0) {
                if (errno == EINTR) {
                    continue; // interrupted by a signal
                }
                ReportServerStopped(ASOCK_WHERE,
                                    "epoll wait error [" + std::string(strerror(errno)) + "]");
                return;
            }
#endif
            for (int i = 0; i < event_cnt; i++) {
#ifdef __APPLE__
                bool is_readable = (EVFILT_READ == kq_events[i].filter);
                bool is_writable = (EVFILT_WRITE == kq_events[i].filter);
#elif __linux__
                bool is_readable = ep_events[i].events & EPOLLIN;
                bool is_writable = ep_events[i].events & EPOLLOUT;
                if (ep_events[i].events & EPOLLERR) {
                    int sock_err = 0; // clear the pending socket error
                    SOCKLEN_T err_len = sizeof(sock_err);
                    getsockopt(listen_socket_, SOL_SOCKET, SO_ERROR, &sock_err, &err_len);
                }
#endif
                if (is_readable) {
                    // Until nothing is left : waiting for every datagram costs much more time.
                    // But not without a limit, the data that is waiting must be sent too.
                    for (size_t cnt = 0; cnt < MAX_RECV_DATAGRAMS && is_need_server_run_; cnt++) {
                        if (!RecvfromData(listen_context_ptr_)) {
                            break;
                        }
                    }
                }
                if (is_writable) {
                    ErrMsgRecorder recorder;
                    if (!SendPendingData(listen_context_ptr_)) {
                        ReportServerStopped(ASOCK_WHERE, recorder.GetMsg());
                        return; //error!
                    }
                    if (!recorder.GetMsg().empty()) {
                        // A datagram that was waiting is lost. SendData() has returned true.
                        ReportWarning(ASOCK_WHERE, recorder.GetMsg());
                    }
                }
            }
        }//while
    }

#ifdef __linux__
    //-------------------------------------------------------------------------
    // Creates what the threads need, one ServerLoop for each. The threads are not running yet.
    bool CreateServerLoops(size_t loop_cnt) {
        uint32_t listen_events = EPOLLIN;
#ifdef EPOLLEXCLUSIVE
        if(loop_cnt > 1) {
            listen_events |= EPOLLEXCLUSIVE; // do not wake up all threads for one client
        }
#endif
        for (size_t i = 0; i < loop_cnt; i++) {
            loops_.push_back(std::unique_ptr<ServerLoop>(new ServerLoop()));
            ServerLoop* loop = loops_.back().get();
            loop->events.resize(max_event_);
            loop->ep_fd = epoll_create1(0);
            if (loop->ep_fd == -1) {
                err_msg_ = "epoll create error ["+ std::string(strerror(errno))+"]";
                return false;
            }
            // Every thread accepts : a long callback of one thread does not delay it.
            listen_context_ptr_->ep_fd = loop->ep_fd;
            if(!ControlEpoll (listen_context_ptr_, listen_events, EPOLL_CTL_ADD)){
                return false;
            }
            if(loop_cnt == 1) {
                break; // nobody hands over a client
            }
            loop->wake_fd = eventfd(0, EFD_NONBLOCK);
            if (loop->wake_fd == -1) {
                err_msg_ = "eventfd error ["+ std::string(strerror(errno))+"]";
                return false;
            }
            loop->wake_ctx.socket = loop->wake_fd;
            loop->wake_ctx.ep_fd  = loop->ep_fd;
            if(!ControlEpoll (&loop->wake_ctx, EPOLLIN, EPOLL_CTL_ADD)){
                return false;
            }
        }
        return true;
    }
#else
    //-------------------------------------------------------------------------
    // Creates what the threads need, one ServerLoop for each. The threads are not running yet.
    bool CreateServerLoops(size_t loop_cnt) {
        for (size_t i = 0; i < loop_cnt; i++) {
            loops_.push_back(std::unique_ptr<ServerLoop>(new ServerLoop()));
            ServerLoop* loop = loops_.back().get();
            loop->events.resize(max_event_);
            loop->kq_fd = kqueue();
            if (loop->kq_fd == -1) {
                err_msg_ = "kqueue error ["  + std::string(strerror(errno)) + "]";
                return false;
            }
            // Every thread accepts : a long callback of one thread does not delay it.
            listen_context_ptr_->kq_fd = loop->kq_fd;
            if(!ControlKq(listen_context_ptr_, EVFILT_READ, EV_ADD )) {
                return false;
            }
            // Triggered by HandOverClient()
            struct kevent wake_event;
            EV_SET(&wake_event, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
            if(kevent(loop->kq_fd, &wake_event, 1, NULL, 0, NULL) == -1) {
                err_msg_ = "kevent error [" + std::string(strerror(errno)) + "]";
                return false;
            }
        }
        return true;
    }
#endif

protected :
    size_t      max_event_ {0}; // events that one thread gets at once
    // TCP, UDP : ip and port. IPC : path
    std::string server_ip_ ;
    std::string server_ipc_socket_path_ ="";
    int         server_port_ {-1};
    int         tls_handshake_timeout_secs_ {10}; // see TlsServerOptions, also for WebSocket
    int         close_timeout_secs_ {10}; // see DisconnectAfterSendById()

    //-------------------------------------------------------------------------
    // Starts the server. The derived class has set the address and the options before.
    // If it fails, everything is released again, and err_msg_ is set.
    bool RunServer() {
        if(is_server_running_ || IsServerThread()) {
            err_msg_ = "error [server is already running]";
            return false;
        }
        StopServer(); // release the resources of a former run
        if(!InitTls()) {
            return false;
        }
        if(!StartServer()) {
            StopServer();
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // WebSocket only. Within a callback of this connection. The request of the client was
    // accepted : the user is notified now.
    void CompleteWebSocketHandshake(Context* ctx_ptr) {
        {//lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            ctx_ptr->is_ws_handshaking = false;
        }
        OnTlsHandshakeCompleted(ctx_ptr);
    }

    //-------------------------------------------------------------------------
    // Sends the same data to all clients. returns how many of them have accepted it, see
    // SendDataById().
    size_t SendDataToAll(const char* data_ptr, size_t len) {
        size_t accepted_cnt = 0;
        for (const uint64_t connection_id : connections_.GetIds()) {
            if (SendDataById(connection_id, data_ptr, len)) {
                accepted_cnt++;
            }
        }
        return accepted_cnt;
    }

    //-------------------------------------------------------------------------
    // Sends this and what is waiting, but nothing after it, see DisconnectAfterSendById().
    // If too much data is waiting already, only this data is dropped.
    // returns false if that connection is already closed
    // This one : within a callback of this connection. The user need not know it yet.
    bool SendLastData(Context* ctx_ptr, const char* data_ptr, size_t len) {
        if (ctx_ptr->IsHandshaking()) {
            tls_handshakes_.Remove(ctx_ptr); // the time limit of closing begins
        }
        std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
        return SendLastDataLocked(ctx_ptr, data_ptr, len);
    }
    bool SendLastDataById(uint64_t connection_id, const char* data_ptr, size_t len) {
        std::unique_lock<std::mutex> ctx_guard;
        Context* ctx_ptr = connections_.FindAndLock(connection_id, ctx_guard);
        if (ctx_ptr == nullptr) {
            err_msg_ = "error [not connected]";
            return false;
        }
        return SendLastDataLocked(ctx_ptr, data_ptr, len);
    }

private:
    //-------------------------------------------------------------------------
    // ctx_lock must be held. See SendLastData().
    bool SendLastDataLocked(Context* ctx_ptr, const char* data_ptr, size_t len) {
        if (!ctx_ptr->is_connected) {
            err_msg_ = "error [not connected]";
            return false;
        }
        if (ctx_ptr->is_disconnect_requested || ctx_ptr->is_disconnect_after_send) {
            return true;
        }
        SendDataLocked(ctx_ptr, data_ptr, len);
        if (!RequestDisconnectAfterSend(ctx_ptr)) {
            RequestDisconnect(ctx_ptr);
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // See ASockOptionBase.
    bool ChangeSocketOptions(const std::vector<SocketOption>& options) override {
        if(is_server_running_ || IsServerThread()) {
            err_msg_ = "error [server is already running]";
            return false;
        }
        KeepSocketOptions(options);
        return true;
    }

    //-------------------------------------------------------------------------
    // Creates the listening socket and starts the threads.
    // returns false if it failed : the caller releases everything.
    bool StartServer() {
        SocketAddress server_addr = {};
        if( sock_usage_ != SOCK_USAGE_IPC_SERVER &&
            !ParseIp(server_ip_, server_port_, &server_addr)) {
            err_msg_ = "invalid ip address [" + server_ip_ + "]";
            return false;
        }
        if( sock_usage_ == SOCK_USAGE_IPC_SERVER ) {
            listen_socket_ = socket(AF_UNIX,SOCK_STREAM,0) ;
        } else if ( sock_usage_ == SOCK_USAGE_TCP_SERVER ) {
            listen_socket_ = socket(server_addr.v4.sin_family,SOCK_STREAM,0) ;
        } else if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
            listen_socket_ = socket(server_addr.v4.sin_family,SOCK_DGRAM,0) ;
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
        // "::" accepts IPv4 clients too. The default is not the same on every system.
        int opt_off=0;
        if (server_addr.v4.sin_family == AF_INET6 &&
            setsockopt(listen_socket_,IPPROTO_IPV6,
                  IPV6_V6ONLY,&opt_off,sizeof(opt_off))==-1) {
            err_msg_ = "setsockopt IPV6_V6ONLY error ["  +
                        std::string(strerror(errno)) + "]";
            return false;
        }
        if(!ApplySocketOptions(listen_socket_, socket_options_)) {
            return false;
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
            result = bind(listen_socket_,
                        (SOCKADDR*)&server_addr,
                         server_addr.GetLen()) ;
        }

        if ( result < 0 ) {
            const std::string reason = strerror(errno);
            if ( sock_usage_ == SOCK_USAGE_IPC_SERVER ) {
                err_msg_ = "bind error [" + reason + " : " + server_ipc_socket_path_ + "]";
            } else {
                err_msg_ = "bind error [" + reason + "]";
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
        if(!CreateServerLoops(sock_usage_ == SOCK_USAGE_UDP_SERVER ? 1 : server_thread_cnt_)) {
            return false;
        }
        is_need_server_run_ = true;
        is_accept_error_reported_ = false;
        is_server_running_  = true;
        running_thread_cnt_ = loops_.size();
        try {
            for (size_t i = 0; i < loops_.size(); i++) {
                server_threads_.push_back(
                    std::thread(&ASockServerBase::ServerThreadMain, this, loops_[i].get()));
            }
        } catch (const std::system_error& e) {
            err_msg_ = "thread create error [" + std::string(e.what()) + "]";
            return false; // the threads that were created are stopped by the caller
        }
        return true;
    }
    /// @endcond
};
} //namespace
#endif
