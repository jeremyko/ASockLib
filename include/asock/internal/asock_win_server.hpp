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

#ifndef ASOCKWINSERVER_HPP
#define ASOCKWINSERVER_HPP

#include <atomic>
#include <thread>
#include <queue>
#include <functional>
#include <chrono>
#include <unordered_set>
#include <vector>
#include <system_error>
#include "asock_win_base.hpp"

namespace asock {
////////////////////////////////////////////////////////////////////////////////
/// The functions that all servers have. Use one of the derived classes.
class ASockServerBase : public ASockWinBase {
public :
    /// Stops the server.
    /// In case of inheritance usage, call StopServer() before your object is destroyed : your
    /// overrides are already gone when this is executed.
    virtual ~ASockServerBase() {
        StopServer();
        ReleaseWinsock();
    }

    /// @cond INTERNAL
    virtual void SetUsage()=0;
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
        // used only by the server
        if (sock_usage_ != SOCK_USAGE_UDP_SERVER) {
            if (send_data_checker_.IsWarningNecessary(ctx_ptr)) {
                ReportError(ASOCK_WHERE, SEND_DATA_WARNING);
            }
        }
        if (!IsValidSendLen(data_ptr, len)) {
            return false;
        }
        std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
        return SendDataLocked(ctx_ptr, data_ptr, len);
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
        if (!IsValidSendLen(data_ptr, len)) {
            return false;
        }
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
        FlushSendBatch(ctx_ptr); // the user was already told that these are sent
        CloseTls(ctx_ptr);
        ctx_ptr->is_disconnect_requested = true;
        shutdown(ctx_ptr->socket, SD_BOTH);
        // shutdown does not complete the outstanding recv if the peer does nothing.
        // -> TerminateClient is invoked there.
        CancelIoEx((HANDLE)ctx_ptr->socket, NULL);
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
        RequestDisconnectAfterSend(ctx_ptr, ctx_guard);
        return true;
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
        if (is_server_running_ || IsServerThread()) {
            err_msg_ = "error [server is already running]";
            return false;
        }
        if (thread_cnt == 0) {
            err_msg_ = "thread count is invalid";
            return false;
        }
        server_thread_cnt_ = thread_cnt;
        return true;
    }
    //-------------------------------------------------------------------------
    /// Is the server running?
    /// It also becomes false if the server had to stop because of an error, see OnError().
    bool IsServerRunning(){
        return is_server_running_;
    }
    //-------------------------------------------------------------------------
    /// Closes all connections and waits for all threads to terminate.
    /// The disconnected callback is not invoked. The server can be run again afterwards.
    /// If this is called within a callback (= server thread), it does not wait : the server stops
    /// after the callbacks have returned, and the rest is released by the next StopServer() call
    /// or by the destructor.
    void StopServer() {
        ASOCK_DBG_LOG("stop server invoked");
        if (IsServerThread()) {
            is_stopping_ = true;
            is_need_accept_ = false;
            is_server_running_ = false;
            return;
        }
        std::lock_guard<std::mutex> stop_guard(stop_lock_);
        is_stopping_ = true;
        is_need_accept_ = false;
        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }
        if (listen_socket_ != INVALID_SOCKET) {
            closesocket(listen_socket_);
            listen_socket_ = INVALID_SOCKET;
        }
        // Closing a socket cancels its outstanding overlapped operations.
        // The memory they refer to can be released only after all of them completed.
        std::vector<Context*> active_ctxs;
        { //lock scope
            std::lock_guard<std::mutex> lock(ctx_cache_lock_);
            active_ctxs.assign(active_ctxs_.begin(), active_ctxs_.end());
        }
        for (size_t i = 0; i < active_ctxs.size(); i++) {
            CloseCtxSocket(active_ctxs[i]);
        }
        while (GetCountOfActiveCtx() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        //terminate worker threads
        for (size_t i = 0; i < worker_threads_.size(); i++) {
            // lpOverlapped NULL means quit
            if (!PostQueuedCompletionStatus(handle_completion_port_, 0, 0, NULL)) {
                BuildErrMsgString((int)GetLastError());
                CloseHandle(handle_completion_port_); // wakes up all workers
                handle_completion_port_ = NULL;
                break;
            }
        }
        for (size_t i = 0; i < worker_threads_.size(); i++) {
            worker_threads_[i].join();
        }
        worker_threads_.clear();
        if (handle_completion_port_ != NULL) {
            CloseHandle(handle_completion_port_);
            handle_completion_port_ = NULL;
        }
        // Remove only the file created by this server.
        if (!bound_ipc_path_.empty()) {
            ASOCK_DBG_LOG("unlink :" << bound_ipc_path_);
            DeleteFileA(bound_ipc_path_.c_str());
            bound_ipc_path_.clear();
        }
        tls_handshakes_.Clear();
        closing_clients_.Clear();
        ClearClientCache();
        ClearPerIoDataCache();
        udp_server_ctx_ptr = nullptr;
        client_cnt_ = 0;
        is_server_running_ = false;
        is_stopping_ = false;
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
        return client_cnt_ ; 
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
            err_msg_ = "getsockopt error [" + GetErrorText(WSAGetLastError()) + "]";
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
    //-------------------------------------------------------------------------
    /// @cond INTERNAL
    // The number of Contexts that are ready for new clients, for tests and debugging.
    size_t GetCountOfContextQueue(){ 
        std::lock_guard<std::mutex> lock(ctx_cache_lock_);
        return queue_ctx_cache_.size(); 
    }
    /// @endcond
    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for new clients.
    /// It is invoked instead of OnClientConnected(), see there for the details.
    /// Call this before running the server.
    /// @return false if cb is null
    bool SetCbOnClientConnected(std::function<void(Context*)> cb) {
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
    bool SetCbOnClientDisconnected(std::function<void(Context*)> cb) {
        if(cb != nullptr) {
            cb_on_client_disconnected_ = cb;
        } else {
            err_msg_ = "callback is null";
            return false;
        }
        return true;
    }

protected :
    /// @cond INTERNAL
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
        if(!InitWinsock()) {
            return false;
        }
        handle_completion_port_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
        if (handle_completion_port_ == NULL) {
            BuildErrMsgString((int)GetLastError());
            return false;
        }
        //--------------------------
        if (!StartWorkerThreads()) {
            StopServer();
            return false;
        }
        //--------------------------
        if (!StartServer()) {
            std::string start_err = err_msg_;
            StopServer();
            err_msg_ = start_err;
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
        std::unique_lock<std::mutex> ctx_guard(ctx_ptr->ctx_lock);
        return SendLastDataLocked(ctx_ptr, ctx_guard, data_ptr, len);
    }
    bool SendLastDataById(uint64_t connection_id, const char* data_ptr, size_t len) {
        std::unique_lock<std::mutex> ctx_guard;
        Context* ctx_ptr = connections_.FindAndLock(connection_id, ctx_guard);
        if (ctx_ptr == nullptr) {
            err_msg_ = "error [not connected]";
            return false;
        }
        return SendLastDataLocked(ctx_ptr, ctx_guard, data_ptr, len);
    }

    // TCP, UDP : ip and port. IPC : path
    std::string       server_ip_ ;
    std::string       server_ipc_socket_path_ = "";
    int               server_port_ {-1};
    // see GetCountOfClients()
    std::atomic<int>  client_cnt_ {0}; 
    std::atomic<bool> is_server_running_  {false};
    // TCP, IPC only. UDP : the socket belongs to udp_server_ctx_ptr.
    SOCKET_T          listen_socket_ {INVALID_SOCKET};
    // Contexts are created in groups of this size, see BuildClientContextCache().
    size_t            max_event_  {0};
    size_t            server_thread_cnt_ {0}; // 0 : SetServerThreadCount() was not called
    std::mutex        callback_lock_ ; // see LockCallback()
    std::vector<std::thread> worker_threads_; // see WorkerThreadRoutine()
    std::unordered_set<Context*> active_ctxs_; // in use = not in queue_ctx_cache_
    std::string       bound_ipc_path_ ; // the socket file that this server created
    std::mutex        stop_lock_ ; // several threads may call StopServer() at once
    ConnectionTable   connections_ ; // for the functions that need a connection_id
    TlsHandshakeTable tls_handshakes_ ; // TLS, WebSocket : the user does not know these yet
    int               tls_handshake_timeout_secs_ {10}; // see TlsServerOptions, also for WebSocket
    TlsHandshakeTable closing_clients_ ; // everything was sent, see DisconnectAfterSendById()
    int               close_timeout_secs_ {10}; // see DisconnectAfterSendById()
    SendDataChecker   send_data_checker_ ;
    std::atomic<bool> is_stopping_{false}; // StopServer() was called : no more callbacks
    std::queue<Context*> queue_ctx_cache_; // ready for new clients
    std::queue<PER_IO_DATA*> queue_per_io_data_cache_; // ready for sending
    std::mutex per_io_data_cache_lock_ ; // for queue_per_io_data_cache_
    std::mutex ctx_cache_lock_ ; // for queue_ctx_cache_ and active_ctxs_
    std::thread accept_thread_; // see AcceptThreadRoutine()
    std::atomic<bool> is_need_accept_{false}; // false : the accept thread must end

private :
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
    // Creates the socket, then starts the accept thread (UDP : starts receiving).
    // The worker threads are running already.
    // returns false if it failed : the caller releases everything.
    bool StartServer() {
        SocketAddress server_addr = {};
        if (sock_usage_ != SOCK_USAGE_IPC_SERVER &&
            !ParseIp(server_ip_, server_port_, &server_addr)) {
            err_msg_ = "invalid ip address [" + server_ip_ + "]";
            return false;
        }
        if ( sock_usage_ == SOCK_USAGE_IPC_SERVER ) {
            listen_socket_ = WSASocketW(AF_UNIX, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
        } else if ( sock_usage_ == SOCK_USAGE_TCP_SERVER ) {
            listen_socket_ = WSASocketW(server_addr.v4.sin_family, SOCK_STREAM, 0, NULL, 0,
                                        WSA_FLAG_OVERLAPPED);
        } else if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
            listen_socket_ = WSASocketW(server_addr.v4.sin_family, SOCK_DGRAM, 0, NULL, 0,
                                        WSA_FLAG_OVERLAPPED);
        }
        if (listen_socket_ == INVALID_SOCKET) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        if(!SetSocketNonBlocking (listen_socket_)) {
            return  false;
        }
        if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
            if(!SetSockoptSndRcvBufUdp(listen_socket_)) {
                return false;
            }
        }
        int opt_on = 1;
        if (sock_usage_ != SOCK_USAGE_IPC_SERVER) {
            // SO_REUSEADDR is not used : on windows, it lets several processes bind
            // the same port at once. It is not necessary for TIME_WAIT either.
            if (sock_usage_ != SOCK_USAGE_UDP_SERVER) {
                if (setsockopt(listen_socket_, SOL_SOCKET, SO_KEEPALIVE, 
                               (char*)&opt_on, sizeof(opt_on)) == SOCKET_ERROR) {
                    BuildErrMsgString(WSAGetLastError());
                    return false;
                }
            }
        }

        // "::" accepts IPv4 clients too. The default is not the same on every system.
        int opt_off = 0;
        if (server_addr.v4.sin_family == AF_INET6 &&
            setsockopt(listen_socket_, IPPROTO_IPV6, IPV6_V6ONLY,
                       (char*)&opt_off, sizeof(opt_off)) == SOCKET_ERROR) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        if (!ApplySocketOptions(listen_socket_, socket_options_)) {
            return false;
        }

        int result = -1;
        if (sock_usage_ == SOCK_USAGE_IPC_SERVER) {
            SOCKADDR_UN ipc_server_addr;
            if (server_ipc_socket_path_.empty() ||
                server_ipc_socket_path_.length() >= sizeof(ipc_server_addr.sun_path)) {
                err_msg_ = "ipc socket path is empty or too long";
                return false;
            }
            memset((void*)&ipc_server_addr, 0x00, sizeof(ipc_server_addr));
            ipc_server_addr.sun_family = AF_UNIX;
            snprintf(ipc_server_addr.sun_path, sizeof(ipc_server_addr.sun_path),
                     "%s", server_ipc_socket_path_.c_str());
            RemoveStaleIpcFile(ipc_server_addr);

            result = bind(listen_socket_, 
                          (SOCKADDR*)&ipc_server_addr, 
                          sizeof(ipc_server_addr));
            if (result == 0) {
                bound_ipc_path_ = server_ipc_socket_path_;
            }

        } else if (sock_usage_ == SOCK_USAGE_TCP_SERVER || 
                   sock_usage_ == SOCK_USAGE_UDP_SERVER) {
            result = bind(listen_socket_, 
                          (SOCKADDR*)&server_addr, 
                          server_addr.GetLen());
        }
        if (result < 0) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        if (sock_usage_ == SOCK_USAGE_IPC_SERVER || 
            sock_usage_ == SOCK_USAGE_TCP_SERVER) {
            result = listen(listen_socket_, SOMAXCONN);
            if (result < 0) {
                BuildErrMsgString(WSAGetLastError());
                return false;
            }
        }
        is_server_running_ = true;
        //XXX start server thread
        if ( sock_usage_ == SOCK_USAGE_UDP_SERVER ) {
            //UDP is special, no thread.
            DisableUdpConnReset(listen_socket_);
            udp_server_ctx_ptr =  PopClientContextFromCache();
            if (udp_server_ctx_ptr == nullptr) {
                return false;
            }
            // From now on the socket belongs to the context.
            udp_server_ctx_ptr->recv_ref_cnt++; // released below
            udp_server_ctx_ptr->socket = listen_socket_;
            udp_server_ctx_ptr->sock_id_copy = listen_socket_;
            udp_server_ctx_ptr->is_connected = true;
            listen_socket_ = INVALID_SOCKET;
            bool is_ok = AssociateWithPort(udp_server_ctx_ptr) &&
                         IssueRecv(udp_server_ctx_ptr); // Start receiving.
            if (!is_ok) {
                TerminateClient(udp_server_ctx_ptr);
            }
            ReleaseCtx(udp_server_ctx_ptr, udp_server_ctx_ptr->recv_ref_cnt);
            return is_ok;
        }
        is_need_accept_ = true;
        accept_thread_ = std::thread (&ASockServerBase::AcceptThreadRoutine, this);
        return true;
    }
    //-------------------------------------------------------------------------
    // Remove a socket file left by a crashed server. A living server is not touched.
    void RemoveStaleIpcFile(const SOCKADDR_UN& addr) {
        SOCKET_T probe = socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe == INVALID_SOCKET) {
            return;
        }
        if (connect(probe, (const SOCKADDR*)&addr, sizeof(addr)) == SOCKET_ERROR) {
            DeleteFileA(addr.sun_path);
        }
        closesocket(probe);
    }
    //-------------------------------------------------------------------------
    // Without this, WSARecvFrom fails with WSAECONNRESET
    // if a former reply was sent to a closed port.
    void DisableUdpConnReset(SOCKET_T sock) {
        BOOL  is_report = FALSE;
        DWORD bytes_returned = 0;
        WSAIoctl(sock, SIO_UDP_CONNRESET, &is_report, sizeof(is_report),
                 NULL, 0, &bytes_returned, NULL, NULL);
    }
    //-------------------------------------------------------------------------
    // From now on, the completed operations of this socket are given to the worker threads.
    bool AssociateWithPort(Context* ctx_ptr) {
        if (NULL == CreateIoCompletionPort((HANDLE)ctx_ptr->socket, handle_completion_port_,
                                           (ULONG_PTR)ctx_ptr, 0)) {
            BuildErrMsgString((int)GetLastError());
            return false;
        }
        return true;
    }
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
    // Hold the result while a callback of this connection is running. Several workers may
    // handle one connection at the same time : one is receiving, others have completed a send.
    // With SetServerThreadCount(1), the accept thread and the worker thread must not invoke any
    // callbacks at the same time.
    std::unique_lock<std::mutex> LockCallback(Context* ctx_ptr) {
        return std::unique_lock<std::mutex>(
            server_thread_cnt_ == 1 ? callback_lock_ : ctx_ptr->callback_lock);
    }
    //-------------------------------------------------------------------------
    // 0 : all operations are completed, the memory can be released.
    size_t GetCountOfActiveCtx() {
        std::lock_guard<std::mutex> lock(ctx_cache_lock_);
        return active_ctxs_.size();
    }
    //-------------------------------------------------------------------------
    // All outstanding operations complete with an error.
    // The Context stays in use until they are handled, see ReleaseCtx().
    // is_graceful false : the peer gets an error (RST) instead of a normal end.
    void CloseCtxSocket(Context* ctx_ptr, bool is_graceful = true) {
        std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
        ctx_ptr->is_connected = false;
        if (ctx_ptr->socket == INVALID_SOCKET) {
            return;
        }
        if (!is_graceful) {
            // force the subsequent closesocket to be abortative.
            LINGER  linger_struct;
            linger_struct.l_onoff = 1;
            linger_struct.l_linger = 0;
            setsockopt(ctx_ptr->socket, SOL_SOCKET, SO_LINGER,
                       (char*)&linger_struct, sizeof(linger_struct));
        }
        if (is_graceful) {
            CloseTls(ctx_ptr);
        }
        shutdown(ctx_ptr->socket, SD_BOTH);
        if (0 != closesocket(ctx_ptr->socket)) {
            ASOCK_DBG_ELOG("sock=" << ctx_ptr->socket
                           << ",close socket error! : " << WSAGetLastError());
        }
        ctx_ptr->socket = INVALID_SOCKET;
    }
    //-------------------------------------------------------------------------
    // Every overlapped operation (and the thread that is preparing the first one)
    // holds a reference. The context goes back to the cache only when the connection
    // is closed and nothing refers to it : otherwise a late completion would affect
    // a new client using the same context.
    void ReleaseCtx(Context* ctx_ptr, std::atomic<int>& ref_cnt) {
        bool is_last = false;
        { //lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            ref_cnt--;
            // no reference is added after is_connected becomes false
            is_last = !ctx_ptr->is_connected &&
                      ctx_ptr->recv_ref_cnt == 0 && ctx_ptr->send_ref_cnt == 0;
        }
        if (is_last) {
            if (ctx_ptr->is_write_closed) {
                closing_clients_.Remove(ctx_ptr);
            }
            connections_.Remove(ctx_ptr); // no effect on UDP
            PushClientContextToCache(ctx_ptr);
        }
    }
    //-------------------------------------------------------------------------
    // ctx_lock must be held. The length was already checked.
    // All packets are sent by this function. Adds the header, encrypts it for TLS, and sends it
    // now or later. returns false if the packet is not accepted, err_msg_ is set.
    bool SendDataLocked(Context* ctx_ptr, const char* data_ptr, size_t len) {
        if (ctx_ptr->socket == INVALID_SOCKET || !ctx_ptr->is_connected ||
            ctx_ptr->is_disconnect_requested || ctx_ptr->is_disconnect_after_send ||
            ctx_ptr->is_tls_handshaking) {
            ASOCK_DBG_ELOG("diconnected socket, failed.");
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
        if (!AddToSendBatch(ctx_ptr, header, data_ptr, len, &is_batched)) {
            return false;
        }
        if (is_batched) {
            return true;
        }
        size_t sent_len = 0;
        if (ctx_ptr->tls == nullptr && IsSendNowPossible(ctx_ptr)) {
            sent_len = TrySendNow(ctx_ptr->socket, header, data_ptr, len,
                                  sock_usage_ == SOCK_USAGE_UDP_SERVER ? &ctx_ptr->client_addr :
                                                                         nullptr);
            if (sent_len == total_len) {
                return true;
            }
        }
        // The rest (usually nothing was sent) is sent asynchronously.
        // This also reports the error if the connection is broken.
        char* send_buffer = new char[total_len]; //XXX alloc
        memcpy(send_buffer,(char*)&header, header_len);
        if (len > 0) {
            memcpy(send_buffer+ header_len, data_ptr, len);
        }
        if (ctx_ptr->tls != nullptr) {
            const bool is_ok = EncryptAndSend(ctx_ptr, send_buffer, total_len);
            delete [] send_buffer;
            return is_ok;
        }
        return SendBuffer(ctx_ptr, send_buffer, total_len, sent_len);
    }
    //-------------------------------------------------------------------------
    // ctx_lock must be held.
    // Former sends that are not completed yet must be sent first : keep the order.
    bool IsSendNowPossible(Context* ctx_ptr) const {
        return ctx_ptr->send_ref_cnt == 0;
    }
    //-------------------------------------------------------------------------
    // ctx_lock must be held. send_buffer is released when it was sent.
    // The first already_sent bytes of send_buffer are skipped.
    // Starts an overlapped send. send_buffer : new[], with the header.
    // returns false if it failed (send_buffer is released too), err_msg_ is set.
    bool SendBuffer(Context* ctx_ptr, char* send_buffer, size_t total_len,
                    size_t already_sent = 0) {
        //ex) several threads send to the same socket...
        //each send needs its own buffer (overlapped, the result is notified asynchronously)
        PER_IO_DATA* per_send_io_data = PopPerIoDataFromCache();
        if (per_send_io_data == nullptr) {
            delete [] send_buffer;
            return false;
        }
        per_send_io_data->send_buffer = send_buffer;
        per_send_io_data->wsabuf.buf = send_buffer + already_sent;
        per_send_io_data->wsabuf.len = (ULONG)(total_len - already_sent);
        per_send_io_data->total_send_len = total_len - already_sent;
        per_send_io_data->sent_len = 0;
        // It stays in memory until the send completes, see ReleaseSendIoData().
        ctx_ptr->pending_send_size += per_send_io_data->total_send_len + PENDING_SEND_ITEM_SIZE;
        return IssueSend(ctx_ptr, per_send_io_data);
    }
    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // data is copied if the socket can not take it now.
    bool SendBatch(Context* ctx_ptr, const char* data, size_t len) override {
        if (!ctx_ptr->is_connected || ctx_ptr->socket == INVALID_SOCKET) {
            return false;
        }
        if (IsSendNowPossible(ctx_ptr)) {
            const int sent_len = send(ctx_ptr->socket, data, (int)len, 0);
            if (sent_len > 0) {
                data += sent_len;
                len -= (size_t)sent_len;
            }
            if (len == 0) {
                return true;
            }
        }
        char* send_buffer = new char[len];
        memcpy(send_buffer, data, len);
        if (!SendBuffer(ctx_ptr, send_buffer, len)) {
            // The user was already told that these packets are sent.
            shutdown(ctx_ptr->socket, SD_BOTH);
            return false;
        }
        return true;
    }
    //-------------------------------------------------------------------------
    // The data was sent, or it can not be sent any more.
    void ReleaseSendIoData(Context* ctx_ptr, PER_IO_DATA* per_io_ctx) {
        ctx_ptr->pending_send_size -= per_io_ctx->total_send_len + PENDING_SEND_ITEM_SIZE;
        PushPerIoDataToCache(per_io_ctx);
    }
    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // Starts sending what wsabuf describes. OnSendCompleted() is invoked when it was sent.
    // If it fails, per_io_ctx is released already.
    bool IssueSend(Context* ctx_ptr, PER_IO_DATA* per_io_ctx) {
        SecureZeroMemory((PVOID)&per_io_ctx->overlapped, sizeof(WSAOVERLAPPED));
        per_io_ctx->io_type = EnumIOType::IO_SEND;
        DWORD dw_send_bytes = 0;
        int result = 0;
        // Count first : another thread may handle the completion before WSASend returns.
        ctx_ptr->send_ref_cnt++;
        if (sock_usage_ == SOCK_USAGE_UDP_SERVER) {
            result = WSASendTo(ctx_ptr->socket, &(per_io_ctx->wsabuf), 1,
                               &dw_send_bytes, 0,
                               (SOCKADDR*)&ctx_ptr->client_addr, ctx_ptr->client_addr.GetLen(),
                               &(per_io_ctx->overlapped), NULL);
        } else {
            result = WSASend(ctx_ptr->socket, &(per_io_ctx->wsabuf), 1,
                             &dw_send_bytes, 0,
                             &(per_io_ctx->overlapped), NULL);
        }
        if (result == SOCKET_ERROR) {
            int last_err = WSAGetLastError();
            if (WSA_IO_PENDING != last_err) {
                ctx_ptr->send_ref_cnt--;
                ReleaseSendIoData(ctx_ptr, per_io_ctx);
                if (sock_usage_ != SOCK_USAGE_UDP_SERVER) {
                    KeepSocketError(ctx_ptr, ASOCK_WHERE, "send", last_err);
                    // The outstanding recv completes -> TerminateClient is invoked there.
                    shutdown(ctx_ptr->socket, SD_BOTH);
                } else {
                    BuildErrMsgString(last_err);
                }
                return false;
            }
        }
        return true;
    }
    //-------------------------------------------------------------------------
    // ctx_guard holds ctx_lock, and the connection must be alive. ctx_guard is released here.
    // Closes the connection after the data that is waiting was sent, see CloseIfAllSent().
    void RequestDisconnectAfterSend(Context* ctx_ptr, std::unique_lock<std::mutex>& ctx_guard) {
        FlushSendBatch(ctx_ptr); // the user was already told that these are sent
        ctx_ptr->is_disconnect_after_send = true;
        ctx_ptr->recv_ref_cnt++; // released below
        ctx_guard.unlock();
        CloseIfAllSent(ctx_ptr); // otherwise OnSendCompleted() does it
        ReleaseCtx(ctx_ptr, ctx_ptr->recv_ref_cnt);
    }
    //-------------------------------------------------------------------------
    // ctx_guard holds ctx_lock, it is released here. See SendLastData().
    bool SendLastDataLocked(Context* ctx_ptr, std::unique_lock<std::mutex>& ctx_guard,
                            const char* data_ptr, size_t len) {
        if (!ctx_ptr->is_connected) {
            err_msg_ = "error [not connected]";
            return false;
        }
        if (ctx_ptr->is_disconnect_requested || ctx_ptr->is_disconnect_after_send) {
            return true;
        }
        SendDataLocked(ctx_ptr, data_ptr, len);
        RequestDisconnectAfterSend(ctx_ptr, ctx_guard);
        return true;
    }
    //-------------------------------------------------------------------------
    // The caller must hold a reference of ctx_ptr. ctx_lock must not be held.
    // After DisconnectAfterSendById(), and if nothing is waiting any more : tells the peer that no
    // more data follows. The connection is closed when the peer closes it, or after some time.
    void CloseIfAllSent(Context* ctx_ptr) {
        { //lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            if (!ctx_ptr->is_disconnect_after_send || ctx_ptr->is_write_closed ||
                ctx_ptr->is_disconnect_requested || ctx_ptr->pending_send_size != 0 ||
                !ctx_ptr->is_connected || ctx_ptr->socket == INVALID_SOCKET) {
                return;
            }
            ctx_ptr->is_write_closed = true;
            CloseTls(ctx_ptr);
            shutdown(ctx_ptr->socket, SD_SEND);
        }
        closing_clients_.Add(ctx_ptr, close_timeout_secs_); // removed by ReleaseCtx()
    }
    //-------------------------------------------------------------------------
    // Only the first call for a connection has an effect.
    // Closes the connection and invokes the disconnected callback. Several threads may call this
    // at once. ctx_lock must not be held.
    // is_graceful false : the peer gets an error (RST) instead of a normal end.
    void TerminateClient(Context* ctx_ptr, bool is_graceful = true) {
        bool is_notified = true;
        { //lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            if (!ctx_ptr->is_connected) {
                return;
            }
            // from now on SendData() of other threads fails
            ctx_ptr->is_connected = false;
            is_notified = !ctx_ptr->IsHandshaking();
        }
        if (!is_notified) {
            // The user does not know this connection.
            ASOCK_DBG_LOG("handshake was not completed");
            tls_handshakes_.Remove(ctx_ptr);
            if (!is_stopping_) {
                ReportCloseReason(ctx_ptr);
            }
            ctx_ptr->user_data.reset(); // see OnWebSocketRequest()
            CloseCtxSocket(ctx_ptr, is_graceful);
            return;
        }
        ASOCK_DBG_LOG(" sock=" << ctx_ptr->sock_id_copy
                << ", send_ref_cnt=" << ctx_ptr->send_ref_cnt
                << ", recv_ref_cnt=" << ctx_ptr->recv_ref_cnt
                << ", connection closing ,graceful="
                << (is_graceful ? "TRUE" : "FALSE"));
        if (sock_usage_ != SOCK_USAGE_UDP_SERVER) {
            client_cnt_--;
            if (!is_stopping_) {
                std::unique_lock<std::mutex> callback_guard = LockCallback(ctx_ptr);
                CallbackScope callback_scope(ctx_ptr);
                ReportCloseReason(ctx_ptr);
                FailFiles(ctx_ptr);
                if (cb_on_client_disconnected_ != nullptr) {
                    cb_on_client_disconnected_(ctx_ptr);
                } else {
                    OnClientDisconnected(ctx_ptr);
                }
                ctx_ptr->user_data.reset();
            }
        }
        CloseCtxSocket(ctx_ptr, is_graceful);
    }
    //-------------------------------------------------------------------------
    // Starts as many as SetServerThreadCount() has set, by default one for each cpu core.
    // UDP : always one. There is only one outstanding recv, more threads would only take turns.
    // returns false if it failed, err_msg_ is set.
    bool StartWorkerThreads() {
        SYSTEM_INFO system_info;
        GetSystemInfo(&system_info);
        size_t worker_cnt = system_info.dwNumberOfProcessors ;
        if (server_thread_cnt_ > 0) {
            worker_cnt = server_thread_cnt_;
        }
        if (sock_usage_ == SOCK_USAGE_UDP_SERVER) {
            worker_cnt = 1;
        }
        ASOCK_DBG_LOG("(server) worker cnt = " << worker_cnt);
        try {
            for (size_t i = 0; i < worker_cnt ; i++) {
                worker_threads_.push_back(
                    std::thread(&ASockServerBase::WorkerThreadRoutine, this, i));
            }
        } catch (const std::system_error& e) {
            err_msg_ = "thread create error [" + std::string(e.what()) + "]";
            return false; // the threads that were created are stopped by the caller
        }
        return true;
    }
    //-------------------------------------------------------------------------
    // The caller must hold a reference of ctx.
    // Starts receiving, OnRecvCompleted() is invoked when data has arrived. There is only one
    // outstanding recv for each connection : its packets are handled one after another.
    // returns false if the connection must be closed
    bool IssueRecv(Context* ctx) {
        std::lock_guard<std::mutex> lock(ctx->ctx_lock);
        PER_IO_DATA* per_io_ctx = ctx->per_recv_io_ctx;
        while (true) {
            if (!ctx->is_connected || ctx->socket == INVALID_SOCKET ||
                ctx->is_disconnect_requested) {
                return false;
            }
            if (ctx->tls == nullptr && ctx->GetBuffer()->GetCumulatedLen() == 0) {
                // Start at the front again : otherwise only the space up to the end of
                // the buffer is used, and one more recv is necessary.
                ctx->GetBuffer()->ReSet();
            } else if (ctx->tls == nullptr) {
                // The rest of the packet follows : then the packet need not be copied.
                ctx->GetBuffer()->MoveToFront(per_io_ctx->is_packet_len_calculated ?
                                              per_io_ctx->complete_recv_len : ASOCK_HEADER_SIZE);
            }
            size_t free_linear_len = ctx->GetBuffer()->GetLinearFreeSpace();
            ASOCK_DBG_LOG("want to recv len = " << free_linear_len);
            if (ctx->tls == nullptr && free_linear_len == 0) {
                SetCloseReason(ctx, ASOCK_WHERE, "no linear free space left");
                return false;
            }
            DWORD dw_flags = 0;
            DWORD dw_recv_bytes = 0;
            SecureZeroMemory((PVOID)& per_io_ctx->overlapped, sizeof(WSAOVERLAPPED));
            //XXX only as much as fits into cumbuffer ...
            per_io_ctx->wsabuf.buf = ctx->GetBuffer()->GetLinearAppendPtr();
            per_io_ctx->wsabuf.len = (ULONG)free_linear_len ;
            if (ctx->tls != nullptr) {
                ctx->tls_recv_buffer.resize(TLS_RECV_LEN);
                per_io_ctx->wsabuf.buf = ctx->tls_recv_buffer.data();
                per_io_ctx->wsabuf.len = (ULONG)TLS_RECV_LEN;
            }
            per_io_ctx->io_type = EnumIOType::IO_RECV;
            // Count first : another thread may handle the completion before WSARecv returns.
            ctx->recv_ref_cnt++;
            int result = -1;
            if (sock_usage_ == SOCK_USAGE_UDP_SERVER) {
                ctx->udp_remote_addr_len = sizeof(ctx->client_addr);
                result = WSARecvFrom(ctx->socket, &(per_io_ctx->wsabuf), 1,
                                     &dw_recv_bytes, &dw_flags,
                                     (struct sockaddr*)& ctx->client_addr,
                                     &ctx->udp_remote_addr_len,
                                     &(per_io_ctx->overlapped), NULL);
            } else {
                result = WSARecv(ctx->socket, &(per_io_ctx->wsabuf), 1,
                                 &dw_recv_bytes, &dw_flags,
                                 &(per_io_ctx->overlapped), NULL);
            }
            if (SOCKET_ERROR != result) {
                return true;
            }
            int last_err = WSAGetLastError();
            if (last_err == WSA_IO_PENDING) {
                return true;
            }
            ctx->recv_ref_cnt--;
            if (sock_usage_ == SOCK_USAGE_UDP_SERVER &&
                (last_err == WSAECONNRESET || last_err == WSAENETRESET ||
                 last_err == WSAEMSGSIZE)) {
                continue; // concerns one datagram only, the socket is still usable
            }
            KeepSocketError(ctx, ASOCK_WHERE, "recv", last_err);
            return false;
        }
    }

    //-------------------------------------------------------------------------
    // ctx_cache_lock_ must be held. Creates max_event_ Contexts.
    bool BuildClientContextCache() {
        Context* ctx_ptr = nullptr;
        for (size_t i = 0; i < max_event_; i++) {
            ctx_ptr = new (std::nothrow) Context();
            if (nullptr == ctx_ptr) {
                err_msg_ = "Context alloc failed !";
                return false;
            }
            ctx_ptr->per_recv_io_ctx = new (std::nothrow) PER_IO_DATA; 
            if (nullptr == ctx_ptr->per_recv_io_ctx) {
                err_msg_ = "per_io_ctx alloc failed !";
                delete ctx_ptr;
                return false;
            }
            if (cumbuffer::OP_RSLT_OK != ctx_ptr->per_recv_io_ctx->cum_buffer.Init(max_data_len_)) {
                err_msg_ = std::string("cumBuffer(recv) Init error : ") +
                    std::string(ctx_ptr->per_recv_io_ctx->cum_buffer.GetErrMsg());
                delete ctx_ptr->per_recv_io_ctx;
                delete ctx_ptr;
                return false;
            }
            ctx_ptr->pending_send_deque.clear();
            ReSetCtxPtr(ctx_ptr);
            queue_ctx_cache_.push(ctx_ptr);
        }
        //ASOCK_LOG("build ctx: queue_ctx_cache_ size =" << queue_ctx_cache_.size());
        return true;
    }
    //-------------------------------------------------------------------------
    // The connection is closed, and nothing refers to the Context any more, see ReleaseCtx().
    // It is kept for a new client.
    void PushClientContextToCache(Context* ctx_ptr) {
        std::lock_guard<std::mutex> lock(ctx_cache_lock_);
        ReSetCtxPtr(ctx_ptr);
        active_ctxs_.erase(ctx_ptr);
        queue_ctx_cache_.push(ctx_ptr);
        //ASOCK_LOG("push: queue ctx cache size = " << queue_ctx_cache_.size());
    }

    //-------------------------------------------------------------------------
    // Deletes the Contexts. All of them must be in the cache : no connection exists any more.
    void ClearClientCache() {
        ASOCK_DBG_LOG("======= clear all ctx cache ======== : " << queue_ctx_cache_.size());
        std::lock_guard<std::mutex> lock(ctx_cache_lock_);
        while (!queue_ctx_cache_.empty()) {
            Context* ctx_ptr = queue_ctx_cache_.front();
            while(!ctx_ptr->pending_send_deque.empty() ) {
                PENDING_SENT pending_sent= ctx_ptr->pending_send_deque.front();
                delete [] pending_sent.pending_sent_data;
                ctx_ptr->pending_send_deque.pop_front();
            }
            //ASOCK_LOG("delete per rec io ctx");
			delete ctx_ptr->per_recv_io_ctx; 
            delete ctx_ptr;
            queue_ctx_cache_.pop();
        }
    }
    //-------------------------------------------------------------------------
    // Prepares the Context for a new client. The socket is already closed.
    void ReSetCtxPtr(Context* ctx_ptr) {
        // The user may still call SendData() with the context of a closed connection.
        std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
        SecureZeroMemory((PVOID)&ctx_ptr->per_recv_io_ctx->overlapped, sizeof(WSAOVERLAPPED));
        ctx_ptr->per_recv_io_ctx->cum_buffer.ReSet();
        if (ctx_ptr->per_recv_io_ctx->cum_buffer.GetCapacity() > max_data_len_) {
            // do not keep the memory of a big packet in the cache
            ctx_ptr->per_recv_io_ctx->cum_buffer.Init(max_data_len_);
        }
        ctx_ptr->socket = INVALID_SOCKET;
        ctx_ptr->sock_id_copy = INVALID_SOCKET;
        ctx_ptr->send_ref_cnt = 0;
        ctx_ptr->recv_ref_cnt = 0;
        ctx_ptr->pending_send_size = 0;
        ctx_ptr->is_send_refused = false;
        ctx_ptr->per_recv_io_ctx->wsabuf.buf = NULL;
        ctx_ptr->per_recv_io_ctx->wsabuf.len = 0;
        ctx_ptr->per_recv_io_ctx->io_type = EnumIOType::IO_UNKNOWN;
        ctx_ptr->per_recv_io_ctx->total_send_len = 0;
        ctx_ptr->per_recv_io_ctx->complete_recv_len = 0;
        ctx_ptr->per_recv_io_ctx->sent_len = 0;
        ctx_ptr->per_recv_io_ctx->is_packet_len_calculated = false;
        ctx_ptr->searched_len = 0;
        ctx_ptr->is_connected = false;
        ctx_ptr->is_disconnect_requested = false;
        ctx_ptr->is_disconnect_after_send = false;
        ctx_ptr->is_write_closed = false;
        ctx_ptr->tls.reset();
        ctx_ptr->is_tls_handshaking = false;
        ctx_ptr->is_ws_handshaking = false;
        ctx_ptr->websocket.reset();
        ctx_ptr->files.reset();
        TakeCloseReason(ctx_ptr);
        while(!ctx_ptr->pending_send_deque.empty() ) {
            PENDING_SENT pending_sent= ctx_ptr->pending_send_deque.front();
            delete [] pending_sent.pending_sent_data;
            ctx_ptr->pending_send_deque.pop_front();
        }
    }
    //-------------------------------------------------------------------------
    // A Context for a new client. If the cache is empty, new ones are created.
    // returns nullptr if there is not enough memory
    Context* PopClientContextFromCache() {
        std::lock_guard<std::mutex> lock(ctx_cache_lock_);
        if (queue_ctx_cache_.empty() && !BuildClientContextCache()) {
            return nullptr;
        }
        Context* ctx_ptr = queue_ctx_cache_.front();
        queue_ctx_cache_.pop();
        ReSetCtxPtr(ctx_ptr);
        active_ctxs_.insert(ctx_ptr);
        return ctx_ptr;
    }

    //-------------------------------------------------------------------------
    // used only by SendData
    // per_io_data_cache_lock_ must be held. Creates max_event_ * 2 objects.
    bool BuildPerIoDataCache() {
        ASOCK_DBG_LOG("queue_per_io_data_cache_ alloc ");
        PER_IO_DATA* per_io_data_ptr = nullptr;
        for (size_t i = 0; i < max_event_ * 2; i++) {
            per_io_data_ptr = new (std::nothrow) PER_IO_DATA;
            if (nullptr == per_io_data_ptr) {
                err_msg_ = "per_io_data alloc failed !";
                return false;
            }
            // used only for sending, so cumbuffer is not necessary now.
            per_io_data_ptr->wsabuf.buf = NULL;
            per_io_data_ptr->wsabuf.len = 0 ;
            per_io_data_ptr->io_type = EnumIOType::IO_UNKNOWN;
            per_io_data_ptr->total_send_len = 0;
            per_io_data_ptr->complete_recv_len = 0;
            per_io_data_ptr->sent_len = 0;
            per_io_data_ptr->is_packet_len_calculated = false;
            SecureZeroMemory((PVOID)&per_io_data_ptr->overlapped, sizeof(WSAOVERLAPPED));
            queue_per_io_data_cache_.push(per_io_data_ptr);
        }
        ASOCK_DBG_LOG("build per io data: queue_per_io_data_cache_ size =" << queue_per_io_data_cache_.size());
        return true;
    }
    //-------------------------------------------------------------------------
    // used only by SendData
    // If the cache is empty, new ones are created. returns nullptr if there is not enough memory
    PER_IO_DATA* PopPerIoDataFromCache() {
        PER_IO_DATA* per_io_data_ptr = nullptr;
        std::lock_guard<std::mutex> lock(per_io_data_cache_lock_);
        if (!queue_per_io_data_cache_.empty()) {
            per_io_data_ptr = queue_per_io_data_cache_.front();
            queue_per_io_data_cache_.pop();
            //ASOCK_LOG("queue_per_io_data_cache_ not empty! -> " << queue_per_io_data_cache_.size());
            return per_io_data_ptr;
        }
        //alloc new !!!
        if (!BuildPerIoDataCache()) {
            return nullptr;
        }
        PER_IO_DATA* rtn_per_io_data_ptr = queue_per_io_data_cache_.front();
        queue_per_io_data_cache_.pop();
        return rtn_per_io_data_ptr;
    }

    //-------------------------------------------------------------------------
    // used only by SendData
    // Releases the data that was sent, and keeps the object for another send.
    void PushPerIoDataToCache(PER_IO_DATA* per_io_data_ptr) {
        std::lock_guard<std::mutex> lock(per_io_data_cache_lock_);
        delete [] per_io_data_ptr->send_buffer; // not wsabuf.buf : it moves if partially sent
        per_io_data_ptr->send_buffer = NULL;
        SecureZeroMemory((PVOID)&per_io_data_ptr->overlapped, sizeof(WSAOVERLAPPED));
        per_io_data_ptr->wsabuf.buf = NULL;
        per_io_data_ptr->wsabuf.len = 0;
        per_io_data_ptr->io_type = EnumIOType::IO_UNKNOWN;
        per_io_data_ptr->total_send_len = 0;
        per_io_data_ptr->complete_recv_len = 0;
        per_io_data_ptr->sent_len = 0;
        //per_io_data_ptr->cum_buffer.ReSet(); //not necessary, used only for sending now
        queue_per_io_data_cache_.push(per_io_data_ptr);
        ASOCK_DBG_LOG("queue_per_io_data_cache_ client cache size = " << queue_per_io_data_cache_.size());
    }

    //-------------------------------------------------------------------------
    // used only by SendData
    // Deletes all objects of the cache.
    void ClearPerIoDataCache() {
        //ASOCK_LOG("~~~~ clear: queue_per_io_data_cache_ size =" << queue_per_io_data_cache_.size());
        std::lock_guard<std::mutex> lock(per_io_data_cache_lock_);
        while (!queue_per_io_data_cache_.empty()) {
            PER_IO_DATA* per_io_data_ptr = queue_per_io_data_cache_.front();
            delete [] per_io_data_ptr->send_buffer;
            delete per_io_data_ptr;
            queue_per_io_data_cache_.pop();
        }
    }
    //-------------------------------------------------------------------------
    // The accept thread. TCP, IPC only. Accepts clients, invokes the connected callback (TLS,
    // WebSocket : not yet) and starts receiving. The worker threads do the rest.
    // It also disconnects clients that do not complete the handshake in time.
    void AcceptThreadRoutine() {
        CurrentServer() = this;
        // Out of resources : it is tried again and again, but the user is told only once.
        bool is_accept_error_reported = false;
        while(is_need_accept_) {
            const auto disconnect = [this](Context* ctx_ptr) {
                std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
                RequestTerminate(ctx_ptr);
            };
            tls_handshakes_.DisconnectExpired([this, &disconnect](Context* ctx_ptr) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE, "handshake error [not completed in time]");
                disconnect(ctx_ptr);
            });
            closing_clients_.DisconnectExpired(disconnect);
            SocketAddress client_addr = {};
            int client_addr_len = sizeof(client_addr);
            const bool is_ipc = sock_usage_ == SOCK_USAGE_IPC_SERVER; // it has no such address
            SOCKET_T client_sock = WSAAccept(listen_socket_,
                                             is_ipc ? NULL : (SOCKADDR*)&client_addr,
                                             is_ipc ? NULL : &client_addr_len, NULL, 0);
            if (client_sock == INVALID_SOCKET) {
                int last_err = WSAGetLastError();
                if (WSAEWOULDBLOCK == last_err) {
                    // Returns as soon as a client connects. Sleeping takes about 16 ms
                    // on windows, even if 1 ms is requested.
                    WSAPOLLFD fdArray = {};
                    fdArray.fd = listen_socket_;
                    fdArray.events = POLLRDNORM;
                    WSAPoll(&fdArray, 1, 10);
                    continue;
                }
                const std::string err_msg = "accept error [" + GetErrorText(last_err) + "]";
                if (last_err == WSAECONNRESET || last_err == WSAECONNABORTED ||
                    last_err == WSAEINTR || last_err == WSATRY_AGAIN ||
                    last_err == WSAEMFILE || last_err == WSAENOBUFS) {
                    // Only this connection is affected, or temporarily out of resources.
                    if ((last_err == WSAEMFILE || last_err == WSAENOBUFS) &&
                        !is_accept_error_reported) {
                        is_accept_error_reported = true;
                        ReportError(ASOCK_WHERE, err_msg);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }
                is_server_running_ = false; // no more accept is possible
                ReportError(ASOCK_WHERE, "the server can not accept clients any more : " + err_msg);
                break;
            }
            is_accept_error_reported = false;
            ErrMsgRecorder recorder; // the reason if it fails
            if (!SetSocketNonBlocking(client_sock)) {
                closesocket(client_sock);
                ReportWarning(ASOCK_WHERE, "client is not accepted : " + recorder.GetMsg());
                continue;
            }
            Context* ctx_ptr = PopClientContextFromCache();
            if (ctx_ptr == nullptr) {
                closesocket(client_sock);
                ReportError(ASOCK_WHERE, "client is not accepted : " + recorder.GetMsg());
                continue;
            }
            ctx_ptr->recv_ref_cnt++; // released below
            { //lock scope
                std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
                ctx_ptr->socket = client_sock;
                ctx_ptr->sock_id_copy = client_sock; //for debuggin
                ctx_ptr->client_addr = client_addr;
            }
            if (!AssociateWithPort(ctx_ptr)) {
                CloseCtxSocket(ctx_ptr);
                ReleaseCtx(ctx_ptr, ctx_ptr->recv_ref_cnt);
                ReportError(ASOCK_WHERE, "client is not accepted : " + recorder.GetMsg());
                continue;
            }
            if (!CreateTlsSession(&ctx_ptr->tls)) {
                CloseCtxSocket(ctx_ptr);
                ReleaseCtx(ctx_ptr, ctx_ptr->recv_ref_cnt);
                ReportError(ASOCK_WHERE, "client is not accepted : " + recorder.GetMsg());
                continue;
            }
            ctx_ptr->is_tls_handshaking = ctx_ptr->tls != nullptr;
            ctx_ptr->is_ws_handshaking = is_websocket_;
            if (ctx_ptr->IsHandshaking()) {
                // The user is notified later, see OnTlsHandshakeCompleted().
                ctx_ptr->is_connected = true;
                tls_handshakes_.Add(ctx_ptr, tls_handshake_timeout_secs_);
                if (!IssueRecv(ctx_ptr)) {
                    TerminateClient(ctx_ptr);
                }
                ReleaseCtx(ctx_ptr, ctx_ptr->recv_ref_cnt);
                continue;
            }
            client_cnt_++;
            ctx_ptr->is_connected = true;
            connections_.Add(ctx_ptr);
            // XXX the callback of the user must be called after iocp was initialized,
            // because the user may send within the callback.
            ASOCK_DBG_LOG("**** accept returns...new client : sock="<<client_sock << " => client total = "<< client_cnt_ );
            { //lock scope
                std::unique_lock<std::mutex> callback_guard = LockCallback(ctx_ptr);
                CallbackScope callback_scope(ctx_ptr);
                if (cb_on_client_connected_ != nullptr) {
                    cb_on_client_connected_(ctx_ptr);
                } else {
                    OnClientConnected(ctx_ptr);
                }
            }
            // Start receiving.
            if (!IssueRecv(ctx_ptr)) {
                TerminateClient(ctx_ptr);
            }
            ReleaseCtx(ctx_ptr, ctx_ptr->recv_ref_cnt);
        } //while
        //ASOCK_LOG("accept thread exiting");
    }

    //-------------------------------------------------------------------------
    // The caller (a worker thread) holds the result of LockCallback().
    void OnTlsHandshakeCompleted(Context* ctx_ptr) override {
        tls_handshakes_.Remove(ctx_ptr);
        if (ctx_ptr->is_ws_handshaking) {
            tls_handshakes_.Add(ctx_ptr, tls_handshake_timeout_secs_);
            return; // see CompleteWebSocketHandshake()
        }
        client_cnt_++;
        connections_.Add(ctx_ptr);
        CallbackScope callback_scope(ctx_ptr);
        if (cb_on_client_connected_ != nullptr) {
            cb_on_client_connected_(ctx_ptr);
        } else {
            OnClientConnected(ctx_ptr);
        }
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. The thread that handles the recv invokes TerminateClient.
    void RequestTerminate(Context* ctx_ptr) {
        if (ctx_ptr->socket == INVALID_SOCKET) {
            return;
        }
        ctx_ptr->is_disconnect_requested = true;
        shutdown(ctx_ptr->socket, SD_BOTH);
        CancelIoEx((HANDLE)ctx_ptr->socket, NULL);
    }

    //-------------------------------------------------------------------------
    //handles the results of the io operations. --> several threads execute this !!!
    void WorkerThreadRoutine(size_t worker_index) {
        CurrentServer() = this;
        while (true) {
            DWORD        bytes_transferred = 0;
            Context*     ctx_ptr = NULL ;
            LPOVERLAPPED lp_overlapped = NULL;
            // After wsarecv was called,
            // GetQueuedCompletionStatus returns only if the client sends or closes the connection.
            BOOL is_ok = GetQueuedCompletionStatus(handle_completion_port_,
                                                   &bytes_transferred, 
                                                   (PULONG_PTR) & ctx_ptr, 
                                                   &lp_overlapped, INFINITE );
            int err = is_ok ? 0 : (int)GetLastError();
            if (lp_overlapped == NULL) {
                // posted by StopServer, or the completion port is not usable any more
                if (!is_ok && err != ERROR_ABANDONED_WAIT_0 && !is_stopping_) {
                    ReportError(ASOCK_WHERE, "a server thread has stopped : " + GetErrorText(err));
                }
                return;
            }
            if (is_stopping_) {
                TerminateClient(ctx_ptr); // the callbacks are not invoked for closed connections
            }
            // The completed operation holds a reference until it is handled.
            PER_IO_DATA* per_io_ctx = (PER_IO_DATA*)lp_overlapped;
            if (per_io_ctx->io_type == EnumIOType::IO_RECV) {
                OnRecvCompleted(worker_index, ctx_ptr, bytes_transferred, err);
                ReleaseCtx(ctx_ptr, ctx_ptr->recv_ref_cnt);
            } else if (per_io_ctx->io_type == EnumIOType::IO_FILE) {
                OnFileSenderPosted(ctx_ptr, per_io_ctx);
                ReleaseCtx(ctx_ptr, ctx_ptr->recv_ref_cnt);
            } else {
                OnSendCompleted(ctx_ptr, per_io_ctx, bytes_transferred, err);
                ReleaseCtx(ctx_ptr, ctx_ptr->send_ref_cnt);
            }
        } //while
    }

    //-------------------------------------------------------------------------
    // A recv is completed : handles the data and starts the next recv.
    // err : 0, or the windows error code
    void OnRecvCompleted(size_t worker_index, Context* ctx_ptr,
                         DWORD bytes_transferred, int err) {
        if (sock_usage_ == SOCK_USAGE_UDP_SERVER) {
            // An error or an empty datagram concerns one datagram only.
            if (err == 0 && ctx_ptr->is_connected) {
                RecvfromData(worker_index, ctx_ptr, bytes_transferred);
            }
            ErrMsgRecorder recorder;
            if (ctx_ptr->is_connected && !IssueRecv(ctx_ptr)) {
                TerminateClient(ctx_ptr);
                is_server_running_ = false;
                if (!recorder.GetMsg().empty()) { // otherwise StopServer() was called
                    ReportError(ASOCK_WHERE, "udp server can not receive any more : " +
                                             recorder.GetMsg());
                }
            }
            return;
        }
        if (err != 0) {
            // client hard close(ERROR_NETNAME_DELETED), or closed by this server
            ASOCK_DBG_LOG("sock=" << ctx_ptr->sock_id_copy << ", recv failed, err=" << err);
            if (!IsClosedByPeer(err)) {
                KeepSocketError(ctx_ptr, ASOCK_WHERE, "recv", err);
            }
            TerminateClient(ctx_ptr, ctx_ptr->is_disconnect_requested); //force close
            return;
        }
        if (bytes_transferred == 0) {
            //graceful disconnect.
            TerminateClient(ctx_ptr);
            return;
        }
        bool is_ok = false;
        { //lock scope
            std::unique_lock<std::mutex> callback_guard = LockCallback(ctx_ptr);
            // Another thread may have closed the connection meanwhile, because a send failed.
            is_ok = ctx_ptr->is_connected && RecvData(worker_index, ctx_ptr, bytes_transferred);
        }
        // Continue to receive messages.
        if (!is_ok || !IssueRecv(ctx_ptr)) {
            TerminateClient(ctx_ptr);
        }
    }

    //-------------------------------------------------------------------------
    // A send is completed : sends the rest if there is any, otherwise releases the data.
    // err : 0, or the windows error code
    void OnSendCompleted(Context* ctx_ptr, PER_IO_DATA* per_io_ctx,
                         DWORD bytes_transferred, int err) {
        if (err != 0) {
            ASOCK_DBG_LOG("sock=" << ctx_ptr->sock_id_copy << ", send failed, err=" << err);
            ReleaseSendIoData(ctx_ptr, per_io_ctx);
            if (!IsClosedByPeer(err)) {
                if (sock_usage_ != SOCK_USAGE_UDP_SERVER) {
                    KeepSocketError(ctx_ptr, ASOCK_WHERE, "send", err);
                } else if (!is_stopping_) {
                    // This datagram is lost. SendData() has returned true.
                    ReportWarning(ASOCK_WHERE, "send error [" + GetErrorText(err) + "]");
                }
            }
            if (ctx_ptr->tls != nullptr) {
                // Another thread may be about to invoke the connected callback.
                std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
                RequestTerminate(ctx_ptr);
            } else if (sock_usage_ != SOCK_USAGE_UDP_SERVER) {
                TerminateClient(ctx_ptr, ctx_ptr->is_disconnect_requested); //force close
            }
            return;
        }
        per_io_ctx->sent_len += bytes_transferred;
        // udp , no partial send
        if (sock_usage_ != SOCK_USAGE_UDP_SERVER &&
            per_io_ctx->sent_len < per_io_ctx->total_send_len) {
            //sends the rest
            bool is_ok = false;
            { //lock scope
                std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
                if (ctx_ptr->is_connected && ctx_ptr->socket != INVALID_SOCKET) {
                    per_io_ctx->wsabuf.buf += bytes_transferred;
                    per_io_ctx->wsabuf.len -= bytes_transferred;
                    is_ok = IssueSend(ctx_ptr, per_io_ctx);
                } else {
                    ReleaseSendIoData(ctx_ptr, per_io_ctx);
                }
                if (!is_ok && ctx_ptr->tls != nullptr) {
                    RequestTerminate(ctx_ptr); // same reason as above
                    return;
                }
            }
            if (!is_ok) {
                TerminateClient(ctx_ptr, false);
            }
            return;
        }
        ReleaseSendIoData(ctx_ptr, per_io_ctx);
        bool is_send_ready = false;
        { //lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            is_send_ready = IsSendReady(ctx_ptr);
        }
        if (is_send_ready) { // otherwise do not wait for a running callback
            std::unique_lock<std::mutex> callback_guard = LockCallback(ctx_ptr);
            NotifySendReady(ctx_ptr);
        }
        if (sock_usage_ != SOCK_USAGE_UDP_SERVER) {
            { //lock scope
                std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
                ResumeFileSender(ctx_ptr);
            }
            CloseIfAllSent(ctx_ptr);
        }
    }

    //-------------------------------------------------------------------------
    // See ASockFileBase. A worker thread gets what is posted here, see OnFileSenderPosted().
    bool StartFileSender(Context* ctx_ptr) override {
        PER_IO_DATA* per_io_ctx = PopPerIoDataFromCache();
        if (per_io_ctx == nullptr) {
            return false;
        }
        per_io_ctx->io_type = EnumIOType::IO_FILE;
        if (!PostFileSender(ctx_ptr, per_io_ctx)) {
            return false;
        }
        ctx_ptr->files->is_sender_active = true;
        return true;
    }
    void StopFileSender(Context* ctx_ptr, bool /*is_finished*/) override {
        ctx_ptr->files->is_sender_active = false; // see OnSendCompleted()
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held, and the connection must not be closed.
    // If it fails, per_io_ctx is released already.
    bool PostFileSender(Context* ctx_ptr, PER_IO_DATA* per_io_ctx) {
        // Not send_ref_cnt : it would keep the pieces from being sent directly.
        ctx_ptr->recv_ref_cnt++;
        if (!PostQueuedCompletionStatus(handle_completion_port_, 0, (ULONG_PTR)ctx_ptr,
                                        &per_io_ctx->overlapped)) {
            ctx_ptr->recv_ref_cnt--;
            BuildErrMsgString((int)GetLastError());
            PushPerIoDataToCache(per_io_ctx);
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // Sends the next pieces of a file. If there are more, it is posted again : meanwhile the
    // threads handle the other connections.
    void OnFileSenderPosted(Context* ctx_ptr, PER_IO_DATA* per_io_ctx) {
        if (SendFilePieces(ctx_ptr)) {
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            if (ctx_ptr->is_connected && ctx_ptr->files != nullptr) {
                ErrMsgRecorder recorder;
                if (!PostFileSender(ctx_ptr, per_io_ctx)) {
                    SetCloseReason(ctx_ptr, ASOCK_WHERE, recorder.GetMsg(),
                                   EnumErrorLevel::LEVEL_ERROR);
                    RequestTerminate(ctx_ptr);
                }
                return;
            }
        }
        PushPerIoDataToCache(per_io_ctx);
    }

private :
    // nullptr : OnClientConnected(), OnClientDisconnected() are invoked instead.
    std::function<void(Context*)> cb_on_client_connected_ {nullptr} ;
    std::function<void(Context*)> cb_on_client_disconnected_ {nullptr};

    /// @endcond
    /// Inheritance usage : override this to be notified of new clients.
    /// TCP, TLS, IPC only. Invoked before the first packet of this client, for TLS and WebSocket
    /// after the handshake is completed. You can already send with SendData(). To send later, keep
    /// Context::connection_id.
    virtual void    OnClientConnected(Context* /*ctx_ptr*/) {}
    /// Inheritance usage : override this to be notified of closed connections.
    /// TCP, TLS, IPC only. Invoked once, whoever closed the connection, but not by StopServer().
    /// Sending fails already. The Context is used for another client afterwards : forget it.
    virtual void    OnClientDisconnected(Context* /*ctx_ptr*/) {}
};
} //namaspace

#endif

