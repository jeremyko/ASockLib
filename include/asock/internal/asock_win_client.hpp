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

#ifndef ASOCKWINCLIENT_HPP
#define ASOCKWINCLIENT_HPP

#include <atomic>
#include <thread>
#include <queue>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <vector>
#include "asock_win_base.hpp"
#include "asock_reconnect.hpp"

namespace asock {
////////////////////////////////////////////////////////////////////////////////
/// The functions that all clients have. Use one of the derived classes.
class ASockClientBase : public ASockWinBase {
public :
    /// Disconnects from the server.
    /// In case of inheritance usage, call Disconnect() before your object is destroyed : your
    /// overrides are already gone when this is executed.
    virtual ~ASockClientBase() {
        Disconnect();
        ReleaseWinsock();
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
    bool SendToServer(const char* data, size_t len) {
        if (!IsValidSendLen(data, len)) {
            return false;
        }
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock); // XXX lock
        if ( !IsUsable() || client_ctx_.socket == INVALID_SOCKET) {
            err_msg_ = "not connected";
            return false;
        }
        if (IsPendingSendFull(&client_ctx_, len)) {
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
        if (!AddToSendBatch(&client_ctx_, header, data, len, &is_batched)) {
            return false;
        }
        if (is_batched) {
            return true;
        }
        size_t sent_len = 0;
        if (!client_ctx_.is_sent_pending && client_ctx_.tls == nullptr) {
            sent_len = TrySendNow(client_ctx_.socket, header, data, len,
                                  sock_usage_ == SOCK_USAGE_UDP_CLIENT ? &udp_server_addr_ :
                                                                         nullptr);
            if (sent_len == total_len) {
                return true;
            }
        }
        // TLS, the socket buffer is full, or an error : SendBuffer handles it.
        char* data_buffer = new char[total_len];
        memcpy(data_buffer, (char*)&header, header_len);
        if (len > 0) {
            memcpy(data_buffer + header_len, data, len);
        }
        bool is_ok = client_ctx_.tls != nullptr ?
                     EncryptAndSend(&client_ctx_, data_buffer, total_len) :
                     SendBuffer(data_buffer + sent_len, total_len - sent_len);
        delete[] data_buffer;
        return is_ok;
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
        if (!IsUsable()) {
            err_msg_ = "send error [not connected]";
            return false;
        }
        return AddFileToSend(&client_ctx_, file);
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
    /// Composition usage : sets the callback for new connections.
    /// It is invoked instead of OnConnectedToServer(), see there for the details.
    /// Call this before connecting.
    /// @return false if cb is null
    bool SetCbOnConnectedToServer(std::function<void()> cb) {
        //for composition usage
        if(cb != nullptr) {
            cb_on_connected_to_server_ = cb;
        } else {
            err_msg_ = "callback is null";
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    /// TCP, TLS, IPC only. The client connects again by itself if the connection is lost.
    /// Off by default : then only OnDisconnectedFromServer() is invoked.
    ///  - It waits for min_wait_ms before the first try. After every try that fails, it waits twice
    ///    as long as before, but not longer than max_wait_ms. The times vary a little (up to a
    ///    quarter less) : the clients of a server that was restarted should not come all at once.
    ///  - It tries until it succeeds, or until you call Disconnect(). Then OnConnectedToServer() is
    ///    invoked. OnError() tells why a try has failed.
    ///  - Until then, SendToServer() returns false. Data that was still waiting to be sent is
    ///    dropped : asock does not know what the server has handled already.
    ///  - The first connection is yours : if InitTcpClient() (or the function of the other
    ///    clients) fails, it returns false and nothing is tried again.
    ///  - If the network is interrupted, nobody tells the client that the connection is lost. Use
    ///    SetKeepAlive() to find out.
    ///
    /// Call this before connecting.
    /// @param min_wait_ms  milliseconds, at least 1
    /// @param max_wait_ms  milliseconds, at least min_wait_ms. The same value : it does not wait
    ///        longer after every try.
    /// @return false if a value is invalid
    bool SetAutoReconnect(int min_wait_ms=1000, int max_wait_ms=30000) {
        if(!reconnect_wait_.SetRange(min_wait_ms, max_wait_ms)) {
            err_msg_ = "reconnect wait time is invalid";
            return false;
        }
        return true;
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
    /// SetAutoReconnect() : every connection has another socket.
    SOCKET_T  GetSocket () { 
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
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
            err_msg_ = "getsockopt error [" + GetErrorText(WSAGetLastError()) + "]";
            return false;
        }
        return true;
    }
    //-------------------------------------------------------------------------
    /// Is the client connected?
    bool IsConnected() { 
        if (IsUsable() && is_client_thread_running_) {
            return true;
        }
        return false;
    }
    //-------------------------------------------------------------------------
    /// Disconnects from the server and waits for the client thread to terminate.
    /// Data that is still waiting to be sent is dropped. OnDisconnectedFromServer() is not
    /// invoked. The client can connect again afterwards.
    /// If the client is just connecting, it gives up : InitTcpClient() of another thread returns
    /// false, and SetAutoReconnect() does not go on.
    /// If this is called within a callback (= client thread), the thread exits
    /// after the callback returns.
    void Disconnect() {
        is_stop_requested_ = true; // must be the first, see StartConnection()
        is_connected_ = false;
        client_ctx_.is_connected = false;
        if (client_thread_id_ == std::this_thread::get_id()) {
            return; // the thread closes the socket when it exits
        }
        std::lock_guard<std::mutex> lock(disconnect_lock_);
        //wait thread exit
        if (client_thread_.joinable()) {
            client_thread_.join();
        }
        CloseClient();
    }

protected :
    /// @cond INTERNAL
    int  connect_timeout_secs_{ 10 }; // for connecting, and the handshake of TLS
    std::atomic<bool> is_connected_ {false}; // false : the client thread must end
    Context     client_ctx_; 
    SocketAddress udp_server_addr_ ;
    SOCKADDR_UN ipc_conn_addr_;
    std::thread client_thread_;
    // To find out if a function is called within a callback. Empty : no thread
    std::atomic<std::thread::id> client_thread_id_ {std::thread::id()};
    std::mutex  disconnect_lock_; // several threads may call Disconnect() at once
    std::atomic<bool> is_stop_requested_ {false}; // Disconnect() was called : do not connect again
    // OnConnectedToServer() is running : only the client thread may send, see IsUsable()
    std::atomic<bool> is_connected_callback_running_ {false};
    // SetSocketOption() was called after TakeSocketOptions(). Needs ctx_lock.
    bool is_option_changed_ {false};
    ReconnectWait reconnect_wait_; // see SetAutoReconnect()
    std::atomic<bool> is_client_thread_running_ {false}; // see IsConnected()
    std::string server_ip_ ;  // or the host name
    std::string server_ipc_socket_path_ = "";
    int         server_port_ {-1};
    // The client thread only. nullptr : the result was given already, see RunClientThread()
    std::shared_ptr<std::promise<bool>> first_result_;
    // connect_timeout_secs_ is over, for the handshake of WebSocket
    std::chrono::steady_clock::time_point connect_deadline_;

    //-------------------------------------------------------------------------
    // WebSocket only, see ASockWebSocketClientBase. The client thread calls these.
    // A new connection begins. returns false if it failed
    virtual bool SendWebSocketRequest() {
        return true;
    }
    // After every event, and at least every 10 ms. returns false if the connection must be closed
    virtual bool CheckWebSocketTime() {
        return true;
    }
    // The user has called Disconnect(), the socket is still open.
    virtual void EndWebSocket() {}

    // The response of the server is valid : from now on, the user knows the connection.
    void CompleteWebSocketHandshake() {
        client_ctx_.is_ws_handshaking = false;
        InvokeServerConnectedHandler();
        ReportFirstResult(); // messages may follow at once, their callbacks need not wait
    }

    //-------------------------------------------------------------------------
    // WebSocket only. Disconnect() was called : sends this before the socket is closed, if that is
    // possible without waiting.
    void SendBeforeClosing(const std::string& data) {
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
        if (client_ctx_.socket == NO_SOCKET || client_ctx_.pending_send_size != 0) {
            return; // the server would get it in the middle of something else
        }
        if (client_ctx_.tls != nullptr) {
            client_ctx_.tls->Encrypt(data.data(), data.length()); // CloseTls() sends it, too
        } else if (send(client_ctx_.socket, data.data(), (int)data.length(), 0) < 0) {
            // The connection may be broken already : ignore errors.
            ASOCK_DBG_LOG("the close frame was not sent");
        }
    }

    //-------------------------------------------------------------------------
    // See ASockOptionBase.
    bool ChangeSocketOptions(const std::vector<SocketOption>& options) override {
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
        if (is_connected_ && client_ctx_.socket != NO_SOCKET &&
            !ApplySocketOptions(client_ctx_.socket, options)) {
            return false;
        }
        is_option_changed_ = true;
        KeepSocketOptions(options);
        return true;
    }

    //-------------------------------------------------------------------------
    // Must be called before a new socket is created : release the former connection.
    // returns false if this is called within a callback
    bool PrepareConnect() {
        if (client_thread_id_ == std::this_thread::get_id()) {
            err_msg_ = "error : can not reconnect within a callback";
            return false;
        }
        Disconnect();
        is_stop_requested_ = false;
        reconnect_wait_.Reset();
        return true;
    }

    //-------------------------------------------------------------------------
    // May this thread use the connection? While OnConnectedToServer() is running, only that
    // callback may : what it sends must be the first.
    bool IsUsable() {
        return is_connected_ && (!is_connected_callback_running_ ||
                                 client_thread_id_ == std::this_thread::get_id());
    }

    //-------------------------------------------------------------------------
    // The options for the socket that is created now.
    std::vector<SocketOption> TakeSocketOptions() {
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
        is_option_changed_ = false;
        return socket_options_;
    }

    //-------------------------------------------------------------------------
    // Another thread may call GetSocket() meanwhile.
    void KeepSocket(SOCKET_T sock) {
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
        client_ctx_.socket = sock;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // Sends once. returns the same as send() : it may be less than len, or SOCKET_ERROR
    int SendRaw(const char* data, size_t len) {
        if (sock_usage_ == SOCK_USAGE_UDP_CLIENT) {
            return sendto(client_ctx_.socket, data, (int)len, 0,
                          (SOCKADDR*)&udp_server_addr_, udp_server_addr_.GetLen());
        }
        return send(client_ctx_.socket, data, (int)len, 0);
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. Sends now, or later if the socket buffer is full.
    // data_buffer : with the header. It is copied if it must wait.
    // returns false if it failed, err_msg_ is set.
    bool SendBuffer(const char* data_buffer, size_t total_len) {
        size_t total_sent = 0;
        //if sent is pending, just push to queue. 
        while( !client_ctx_.is_sent_pending && total_sent < total_len ) {
            //UDP : all or nothing. no partial sent
            int sent_len = SendRaw(data_buffer + total_sent, total_len - total_sent);
            if(sent_len != SOCKET_ERROR) {
                total_sent += sent_len ;
                continue;
            }
            int last_err = WSAGetLastError();
            if (WSAEWOULDBLOCK == last_err) {
                client_ctx_.is_sent_pending = true; //send later
                break;
            }
            if (sock_usage_ == SOCK_USAGE_UDP_CLIENT) {
                BuildErrMsgString(last_err);
            } else {
                KeepSocketError(&client_ctx_, ASOCK_WHERE, "send", last_err);
                // The client thread detects this, closes the socket
                // and invokes the disconnected callback.
                shutdown(client_ctx_.socket, SD_BOTH);
            }
            return false;
        }//while
        if (total_sent < total_len) {
            PENDING_SENT pending_sent;
            pending_sent.pending_sent_len = total_len - total_sent;
            pending_sent.pending_sent_data = new char [pending_sent.pending_sent_len];
            memcpy(pending_sent.pending_sent_data, data_buffer + total_sent,
                   pending_sent.pending_sent_len);
            client_ctx_.pending_send_deque.push_back(pending_sent);
            client_ctx_.pending_send_size +=
                pending_sent.pending_sent_len + PENDING_SEND_ITEM_SIZE;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held
    // is_connected_ is not checked : Disconnect() may have been called after sending.
    bool SendBatch(Context* /*ctx_ptr*/, const char* data, size_t len) override {
        return client_ctx_.socket != INVALID_SOCKET && SendBuffer(data, len);
    }

    //-------------------------------------------------------------------------
    // See ASockFileBase. ProcessEvent() waits until the socket is writable.
    bool StartFileSender(Context* ctx_ptr) override {
        ctx_ptr->files->is_sender_active = true;
        return true;
    }
    void StopFileSender(Context* ctx_ptr, bool is_finished) override {
        if (is_finished) {
            ctx_ptr->files->is_sender_active = false;
        }
    }

    //-------------------------------------------------------------------------
    // Closes the socket and drops the data that is waiting. Has no effect if it is closed already.
    void CloseSocket() {
        std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
        client_ctx_.is_connected = false;
        if (client_ctx_.socket != INVALID_SOCKET) {
            CloseTls(&client_ctx_);
            shutdown(client_ctx_.socket, SD_BOTH);
            if (0 != closesocket(client_ctx_.socket)) {
                ASOCK_DBG_ELOG("close socket error! : " << WSAGetLastError());
            }
            client_ctx_.socket = INVALID_SOCKET;
        }
        client_ctx_.tls.reset();
        ClearPendingSend(&client_ctx_);
    }

    //-------------------------------------------------------------------------
    // No other thread may be using the connection : the client thread calls this, or it has ended.
    // Releases everything that belongs to the connection.
    void CloseClient() {
        CloseSocket();
        if (client_ctx_.per_recv_io_ctx) {
            delete client_ctx_.per_recv_io_ctx;
            client_ctx_.per_recv_io_ctx = NULL; // because the destructor calls this too
        }
        client_ctx_.searched_len = 0;
        client_ctx_.files.reset();
        client_ctx_.websocket.reset();
        client_ctx_.user_data.reset();
        TakeCloseReason(&client_ctx_);
    }

    //-------------------------------------------------------------------------
    // returns false if the connection is broken
    // Sends the data that is waiting, as much as the socket takes. Invoked if the socket is
    // writable.
    bool ClientSendPendingData() {
        std::lock_guard<std::mutex> guard(client_ctx_.ctx_lock);
        while(!client_ctx_.pending_send_deque.empty()) {
            PENDING_SENT& pending_sent = client_ctx_.pending_send_deque.front();
            int sent_len = SendRaw(pending_sent.pending_sent_data,
                                   pending_sent.pending_sent_len);
            if( sent_len == SOCKET_ERROR ) {
                int last_err = WSAGetLastError();
                if (WSAEWOULDBLOCK == last_err) {
                    return true; //next time
                }
                if ( sock_usage_ != SOCK_USAGE_UDP_CLIENT ) {
                    KeepSocketError(&client_ctx_, ASOCK_WHERE, "send", last_err);
                    return false;
                }
                // udp : drop this datagram only
                BuildErrMsgString(last_err);
            } else if((size_t)sent_len < pending_sent.pending_sent_len) {
                //TCP : partial sent ---> moves the rest to the front
                pending_sent.pending_sent_len -= sent_len;
                client_ctx_.pending_send_size -= sent_len;
                memmove(pending_sent.pending_sent_data,
                        pending_sent.pending_sent_data + sent_len,
                        pending_sent.pending_sent_len);
                return true; //next time
            }
            client_ctx_.pending_send_size -=
                pending_sent.pending_sent_len + PENDING_SEND_ITEM_SIZE;
            delete [] pending_sent.pending_sent_data;
            client_ctx_.pending_send_deque.pop_front();
        } //while
        client_ctx_.is_sent_pending = false; //sent all data
        return true;
    }

    //-------------------------------------------------------------------------
    // Connects to the server that the derived class has set, and starts the client thread.
    // If it fails, everything is released again.
    bool ConnectToServer() {
        bool is_ok = false;
        {//lock scope
            // Disconnect() of another thread waits until the client does not try any more.
            std::lock_guard<std::mutex> lock(disconnect_lock_);
            is_ok = TryConnect() && RunClientThread();
        }
        if (!is_ok) {
            if (is_stop_requested_) {
                err_msg_ = "connect error [Disconnect() was called]";
            }
            Disconnect();
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // TCP, UDP only. Finds the addresses of the server and creates client_ctx_.socket.
    // TCP : it is connected already. UDP : nobody knows which address answers, so an IPv4 one is
    // preferred, for servers that do not use IPv6.
    // options : for TCP, they must be set before connecting
    bool OpenSocket(const std::chrono::steady_clock::time_point& deadline,
                    const std::vector<SocketOption>& options) {
        std::vector<SocketAddress> addresses;
        std::string err_msg;
        if (!ResolveHost(server_ip_, server_port_, deadline,
                         [this](int error) { return GetErrorText(error); },
                         &addresses, &err_msg,
                         [this] { return is_stop_requested_.load(); })) {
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
            KeepSocket(socket(udp_server_addr_.v4.sin_family, SOCK_DGRAM, 0));
            return true; // the caller checks it
        }
        AddressConnector connector;
        std::string option_err_msg;
        KeepSocket(connector.Connect(addresses, deadline,
                                     [this, &options, &option_err_msg](SOCKET_T sock) {
            if (!ApplySocketOptions(sock, options)) {
                option_err_msg = GetLastErrMsg();
                return false;
            }
            return SetSocketNonBlocking(sock);
        }, [this] { return is_stop_requested_.load(); }));
        if (client_ctx_.socket != NO_SOCKET) {
            return true;
        }
        if (!option_err_msg.empty()) {
            err_msg_ = option_err_msg;
            return false;
        }
        if (connector.errors.size() < addresses.size()) {
            // Before Windows 10 2004, WSAPoll does not report a refused connection.
            err_msg_ = "connect timeout";
            return false;
        }
        if (addresses.size() == 1) {
            BuildErrMsgString(connector.errors[0].second);
            return false;
        }
        for (const auto& error : connector.errors) {
            std::string ip;
            GetAddressText(error.first, &ip, nullptr);
            err_msg += (err_msg.empty() ? "" : ", ") + ip + " : " + GetErrorText(error.second);
        }
        err_msg_ = "connect error [" + err_msg + "]";
        return false;
    }

    //-------------------------------------------------------------------------
    // returns false if it failed : the caller releases everything.
    bool TryConnect() {
        const std::chrono::steady_clock::time_point deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(connect_timeout_secs_);
        connect_deadline_ = deadline;
        const std::vector<SocketOption> options = TakeSocketOptions();
        if (sock_usage_ == SOCK_USAGE_IPC_CLIENT) {
            KeepSocket(socket(AF_UNIX,SOCK_STREAM,0));
        } else if (!OpenSocket(deadline, options)) {
            return false;
        }
        if (client_ctx_.socket == INVALID_SOCKET) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        if (!SetSocketNonBlocking(client_ctx_.socket)) {
            return  false;
        }
        client_ctx_.per_recv_io_ctx = new (std::nothrow) PER_IO_DATA; // see CloseClient()
        if (client_ctx_.per_recv_io_ctx == nullptr) {
            err_msg_ = "mem alloc failed";
            return false;
        }
        if (cumbuffer::OP_RSLT_OK != client_ctx_.per_recv_io_ctx->cum_buffer.Init(max_data_len_)) {
            err_msg_ = std::string("cumBuffer Init error :") +
                        client_ctx_.per_recv_io_ctx->cum_buffer.GetErrMsg();
            return false;
        }
        if (sock_usage_ == SOCK_USAGE_UDP_CLIENT) {
            if (!SetSockoptSndRcvBufUdp(client_ctx_.socket) ||
                !ApplySocketOptions(client_ctx_.socket, options)) {
                return false;
            }
            return StartConnection();
        }
        if (sock_usage_ == SOCK_USAGE_TCP_CLIENT) {
            return StartTls(deadline) && StartConnection(); // connected, see OpenSocket()
        }

        if (!ApplySocketOptions(client_ctx_.socket, options)) {
            return false;
        }
        int result = connect(client_ctx_.socket, (SOCKADDR*)&ipc_conn_addr_,
                             (SOCKLEN_T)sizeof(SOCKADDR_UN));
        if (result == SOCKET_ERROR) {
            int last_err = WSAGetLastError();
            if (last_err != WSAEWOULDBLOCK) {
                BuildErrMsgString(last_err);
                return false;
            }
        }
        //wait for connected
        WSAPOLLFD fdArray = {};
        fdArray.fd = client_ctx_.socket;
        fdArray.events = POLLWRNORM;
        result = WaitForSocket(&fdArray, deadline);
        if (SOCKET_ERROR == result) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        if (result == 0) {
            // Before Windows 10 2004, WSAPoll does not report a refused connection.
            err_msg_ = "connect timeout";
            return false;
        }
        int sock_err = 0;
        SOCKLEN_T err_len = sizeof(sock_err);
        if (getsockopt(client_ctx_.socket, SOL_SOCKET, SO_ERROR,
                       (char*)&sock_err, &err_len) == SOCKET_ERROR) {
            BuildErrMsgString(WSAGetLastError());
            return false;
        }
        if (sock_err != 0) {
            BuildErrMsgString(sock_err);
            return false;
        }
        if (!(fdArray.revents & POLLWRNORM) ||
            (fdArray.revents & (POLLERR | POLLNVAL))) {
            err_msg_ = "connect error";
            return false;
        }
        return StartTls(deadline) && StartConnection();
    }
    //-------------------------------------------------------------------------
    // Like WSAPoll(). returns 0 if the time is over or if Disconnect() was called
    int WaitForSocket(WSAPOLLFD* fdArray, const std::chrono::steady_clock::time_point& deadline) {
        while (!is_stop_requested_) {
            const long long remained_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                deadline - std::chrono::steady_clock::now()).count();
            const int result = WSAPoll(fdArray, 1, remained_ms > STOP_CHECK_INTERVAL_MS ?
                               STOP_CHECK_INTERVAL_MS : remained_ms > 0 ? (int)remained_ms : 0);
            if (result != 0 || remained_ms <= 0) {
                return result;
            }
        }
        return 0;
    }
    //-------------------------------------------------------------------------
    // Waits until the handshake is completed. Does nothing without TLS.
    bool StartTls(const std::chrono::steady_clock::time_point& deadline) {
        if (!InitTls() || !CreateTlsSession(&client_ctx_.tls)) {
            return false;
        }
        if (client_ctx_.tls == nullptr) {
            return true;
        }
        client_ctx_.tls_recv_buffer.resize(TLS_RECV_LEN);
        std::vector<char> to_send;
        size_t sent_len = 0;
        while (true) {
            const EnumTlsResult result = client_ctx_.tls->Handshake();
            if (!client_ctx_.tls->TakeEncrypted(&to_send)) {
                err_msg_ = client_ctx_.tls->GetErrMsg();
                return false;
            }
            while (sent_len < to_send.size()) {
                const int len = send(client_ctx_.socket, to_send.data() + sent_len,
                                     (int)(to_send.size() - sent_len), 0);
                if (len != SOCKET_ERROR) {
                    sent_len += len;
                } else if (result == EnumTlsResult::TLS_FAILED) {
                    break; // the reason is more important than this error
                } else if (!WaitForHandshake(POLLWRNORM, deadline)) {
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
            int recved_len = 0;
            while ((recved_len = recv(client_ctx_.socket, client_ctx_.tls_recv_buffer.data(),
                                      (int)TLS_RECV_LEN, 0)) == SOCKET_ERROR) {
                if (!WaitForHandshake(POLLRDNORM, deadline)) {
                    return false;
                }
            }
            if (recved_len == 0) {
                err_msg_ = "tls handshake error [disconnected by the server]";
                return false;
            }
            if (!client_ctx_.tls->PutEncrypted(client_ctx_.tls_recv_buffer.data(), recved_len)) {
                err_msg_ = client_ctx_.tls->GetErrMsg();
                return false;
            }
        } //while
    }
    //-------------------------------------------------------------------------
    // send or recv has just failed : WSAGetLastError() is its result.
    // Waits until the socket is readable or writable (events).
    // returns false if the time is over or the connection is broken, otherwise try again
    bool WaitForHandshake(short events, const std::chrono::steady_clock::time_point& deadline) {
        const int last_err = WSAGetLastError();
        if (last_err != WSAEWOULDBLOCK) {
            BuildErrMsgString(last_err);
            return false;
        }
        WSAPOLLFD fdArray = {};
        fdArray.fd = client_ctx_.socket;
        fdArray.events = events;
        if (WaitForSocket(&fdArray, deadline) == 0) {
            err_msg_ = "tls handshake timeout";
            return false;
        }
        return true;
    }
    //-------------------------------------------------------------------------
    // Connected, and the handshake of TLS is completed : from now on, the connection can be used.
    // returns false if it failed, or if Disconnect() was called
    bool StartConnection() {
        {//lock scope
            std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
            if (is_option_changed_ && !ApplySocketOptions(client_ctx_.socket, socket_options_)) {
                return false;
            }
            is_connected_callback_running_ = sock_usage_ != SOCK_USAGE_UDP_CLIENT;
            client_ctx_.is_disconnect_requested = false;
            client_ctx_.is_ws_handshaking = is_websocket_;
            client_ctx_.is_connected = true;
            is_connected_ = true;
        }
        if (is_stop_requested_) { // Disconnect() may have reset them already
            client_ctx_.is_connected = false;
            is_connected_ = false;
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // Starts the client thread, and waits until OnConnectedToServer() has returned.
    // returns false if Disconnect() was called meanwhile
    bool RunClientThread() {
        const std::shared_ptr<std::promise<bool>> promise = std::make_shared<std::promise<bool>>();
        std::future<bool> is_usable = promise->get_future();
        is_client_thread_running_ = true; // before the thread starts : it may finish immediately
        client_thread_ = std::thread(&ASockClientBase::ClientThreadRoutine, this, promise);
        return is_usable.get();
    }

    //-------------------------------------------------------------------------
    // The client thread. It ends if Disconnect() was called, or if the connection is lost and
    // SetAutoReconnect() is not used.
    // is_usable : gets the result of the first connection, see RunClientThread()
    void ClientThreadRoutine(const std::shared_ptr<std::promise<bool>>& is_usable) {
        client_thread_id_ = std::this_thread::get_id();
        first_result_ = is_usable;
        const bool is_ok = StartUse();
        ReportFirstResult();
        if (is_ok) {
            HandleConnection();
            while (Reconnect()) {
                HandleConnection();
            }
        }
        is_client_thread_running_ = false;
        client_thread_id_ = std::thread::id();
        ASOCK_DBG_LOG("client thread exited");
    }

    //-------------------------------------------------------------------------
    // The last step of connecting : the user is notified, for WebSocket after its handshake.
    // returns false if the handshake failed, err_msg_ is set
    bool StartUse() {
        if (is_websocket_) {
            return PerformWebSocketHandshake();
        }
        InvokeServerConnectedHandler();
        return true;
    }

    //-------------------------------------------------------------------------
    // Lets RunClientThread() return. Has no effect if it has returned already.
    void ReportFirstResult() {
        if (first_result_ != nullptr) {
            first_result_->set_value(is_connected_);
            first_result_.reset();
        }
    }

    //-------------------------------------------------------------------------
    // WebSocket only. Sends the request, and handles events until the response is complete, see
    // CompleteWebSocketHandshake(). If the connection is lost after that, HandleConnection()
    // finds it out again.
    // returns false if it failed, err_msg_ is set. true, too, if the user called Disconnect() in
    // OnConnectedToServer()
    bool PerformWebSocketHandshake() {
        bool is_ok = SendWebSocketRequest();
        while (is_ok && is_connected_ && client_ctx_.is_ws_handshaking) {
            if (std::chrono::steady_clock::now() >= connect_deadline_) {
                SetCloseReason(&client_ctx_, ASOCK_WHERE, "websocket handshake timeout");
                break;
            }
            is_ok = ProcessEvent();
        }
        if (!client_ctx_.is_ws_handshaking) {
            return true;
        }
        is_connected_ = false;
        client_ctx_.is_connected = false;
        const std::shared_ptr<ErrorInfo> reason = TakeCloseReason(&client_ctx_);
        err_msg_ = reason != nullptr ? reason->msg :
                                       "websocket handshake error [disconnected by the server]";
        return false;
    }

    //-------------------------------------------------------------------------
    // Handles the events of the connection, until it is lost or Disconnect() was called.
    void HandleConnection() {
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        // Data that arrived together with the end of the handshake : no event reports it.
        bool is_ok = client_ctx_.tls == nullptr || HandleDecryptedData(&client_ctx_);
        while (is_connected_ && is_ok) {
            is_ok = ProcessEvent() && (!is_websocket_ || CheckWebSocketTime());
        }
        // is_connected_ is false here if Disconnect() was called by the user.
        bool is_closed_by_user = !is_connected_.exchange(false);
        if (is_closed_by_user && is_websocket_) {
            EndWebSocket();
        }
        CloseSocket();
        reconnect_wait_.OnConnectionLost(std::chrono::steady_clock::now() - start);
        if (!is_closed_by_user) {
            ReportCloseReason(&client_ctx_);
            FailFiles(&client_ctx_);
            InvokeServerDisconnectedHandler();
        }
    }

    //-------------------------------------------------------------------------
    // The connection was lost : tries again and again to connect, see SetAutoReconnect().
    // returns false if the client thread must end
    bool Reconnect() {
        if (!reconnect_wait_.IsUsed() || sock_usage_ == SOCK_USAGE_UDP_CLIENT) {
            return false;
        }
        CloseClient();
        while (reconnect_wait_.Wait(is_stop_requested_)) {
            ErrMsgRecorder recorder;
            if (TryConnect() && StartUse()) {
                return true;
            }
            CloseClient();
            if (!is_stop_requested_) {
                ReportWarning(ASOCK_WHERE, "connecting again failed : " + recorder.GetMsg());
            }
        }
        return false;
    }

    //-------------------------------------------------------------------------
    // returns false if the connection is closed or broken
    // Waits for an event for 10 ms (at most) and handles it. The time is short, because the thread
    // must notice that Disconnect() was called.
    bool ProcessEvent() {
        WSAPOLLFD fdArray = {};
        { //lock scope
            std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
            fdArray.fd = client_ctx_.socket;
            fdArray.events = POLLRDNORM;
            if (client_ctx_.is_sent_pending ||
                (client_ctx_.files != nullptr && client_ctx_.files->is_sender_active)) {
                fdArray.events |= POLLWRNORM;
            }
        }
        int result = WSAPoll(&fdArray, 1, 10);
        if (SOCKET_ERROR == result) {
            SetCloseReason(&client_ctx_, ASOCK_WHERE,
                           "poll error [" + GetErrorText(WSAGetLastError()) + "]",
                           EnumErrorLevel::LEVEL_ERROR);
            return false;
        }
        if (result == 0) {
            return true; //timeout
        }
        if (fdArray.revents & POLLNVAL) {
            SetCloseReason(&client_ctx_, ASOCK_WHERE, "invalid socket",
                           EnumErrorLevel::LEVEL_ERROR);
            return false;
        }
        // POLLERR, POLLHUP : unread data may still remain. recv reports the end or the error.
        if (fdArray.revents & (POLLRDNORM | POLLERR | POLLHUP)) {
            if (!RecvFromServer()) {
                return false;
            }
            if (!is_connected_) {
                return true; // Disconnect() was called in the callback
            }
        }
        if (fdArray.revents & POLLWRNORM) {
            ErrMsgRecorder recorder;
            if (!ClientSendPendingData()) {
                return false;
            }
            if (sock_usage_ == SOCK_USAGE_UDP_CLIENT && !recorder.GetMsg().empty()) {
                // A datagram that was waiting is lost. SendToServer() has returned true.
                ReportWarning(ASOCK_WHERE, "send error [" + recorder.GetMsg() + "]");
            }
            NotifySendReady(&client_ctx_);
            {//lock scope
                std::lock_guard<std::mutex> lock(client_ctx_.ctx_lock);
                ResumeFileSender(&client_ctx_);
            }
            SendFilePieces(&client_ctx_); // if there is more, this event arrives again
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // returns false if the connection is closed or broken
    // Receives once, and invokes the callback for every complete packet.
    bool RecvFromServer() {
        if (client_ctx_.tls != nullptr) {
            return RecvEncryptedFromServer();
        }
        CumBuffer* buffer = client_ctx_.GetBuffer();
        if (buffer->GetCumulatedLen() == 0) {
            // Start at the front again : otherwise only the space up to the end of
            // the buffer is used, and one more recv is necessary.
            buffer->ReSet();
        } else {
            // The rest of the packet follows : then the packet need not be copied.
            const PER_IO_DATA* per_io_ctx = client_ctx_.per_recv_io_ctx;
            buffer->MoveToFront(per_io_ctx->is_packet_len_calculated ?
                                per_io_ctx->complete_recv_len : ASOCK_HEADER_SIZE);
        }
        size_t want_recv_len = buffer->GetLinearFreeSpace();
        if (want_recv_len == 0) {
            SetCloseReason(&client_ctx_, ASOCK_WHERE, "no linear free space left");
            return false;
        }
        const bool is_udp = (sock_usage_ == SOCK_USAGE_UDP_CLIENT);
        int ret = -1;
        if (is_udp) {
            client_ctx_.udp_remote_addr_len = sizeof(client_ctx_.client_addr);
            ret = recvfrom(client_ctx_.socket,
                           buffer->GetLinearAppendPtr(), (int)want_recv_len, 0,
                           (struct sockaddr*)&client_ctx_.client_addr,
                           &client_ctx_.udp_remote_addr_len);
        } else {
            ret = recv(client_ctx_.socket,
                       buffer->GetLinearAppendPtr(), (int)want_recv_len, 0);
        }
        if (SOCKET_ERROR == ret) {
            int last_err = WSAGetLastError();
            if (last_err == WSAEWOULDBLOCK || last_err == WSAEINTR) {
                return true;
            }
            if (is_udp && (last_err == WSAECONNRESET || last_err == WSAENETRESET ||
                           last_err == WSAEMSGSIZE)) {
                // Result of a former send, or a truncated datagram : not fatal.
                return true;
            }
            KeepSocketError(&client_ctx_, ASOCK_WHERE, "recv", last_err);
            return false;
        }
        ASOCK_DBG_LOG("client recved : " << ret <<" bytes");
        if (is_udp) {
            return RecvfromData(0, &client_ctx_, (DWORD)ret);
        }
        if (ret == 0) {
            return false; //disconnected
        }
        return RecvData(0, &client_ctx_, (DWORD)ret);
    }

    //-------------------------------------------------------------------------
    // TLS only. returns false if the connection is closed or broken
    // Receives once, decrypts it, and invokes the callback for every complete packet.
    bool RecvEncryptedFromServer() {
        const int ret = recv(client_ctx_.socket, client_ctx_.tls_recv_buffer.data(),
                             (int)TLS_RECV_LEN, 0);
        if (SOCKET_ERROR == ret) {
            int last_err = WSAGetLastError();
            if (last_err == WSAEWOULDBLOCK || last_err == WSAEINTR) {
                return true;
            }
            KeepSocketError(&client_ctx_, ASOCK_WHERE, "recv", last_err);
            return false;
        }
        if (ret == 0) {
            return false; //disconnected
        }
        return RecvData(0, &client_ctx_, (DWORD)ret);
    }

    //-------------------------------------------------------------------------
    // From now on, the user knows this connection. Other threads may use it after the callback.
    void InvokeServerConnectedHandler() {
        if (is_connected_ && sock_usage_ != SOCK_USAGE_UDP_CLIENT) {
            if (cb_on_connected_to_server_ != nullptr) {
                cb_on_connected_to_server_();
            } else {
                OnConnectedToServer();
            }
        }
        is_connected_callback_running_ = false;
    }

    //-------------------------------------------------------------------------
    // The connection was lost. Not invoked if the user called Disconnect().
    void InvokeServerDisconnectedHandler() {
        if (cb_on_disconnected_from_server_ != nullptr) {
            cb_on_disconnected_from_server_();
        } else {
            OnDisconnectedFromServer();
        }
    }
    //-------------------------------------------------------------------------
    // nullptr : OnConnectedToServer(), OnDisconnectedFromServer() are invoked instead.
    std::function<void()> cb_on_connected_to_server_ {nullptr} ;
    std::function<void()> cb_on_disconnected_from_server_ {nullptr} ;
    /// @endcond
    /// Inheritance usage : override this to be notified every time the client has connected. This
    /// is the first connection, and with SetAutoReconnect() every later one. TCP, TLS, IPC only.
    /// This is the place for a login : SendToServer() returns false if it is called before this
    /// function, or by another thread while this function is running. So your data is the first
    /// that the server gets. InitTcpClient() returns after this function has returned.
    /// You must not wait for the answer of the server inside this function : it would never arrive,
    /// because the client starts to receive only after this function has returned. A short message
    /// like the login can be sent here. The answer is given to OnRecvedCompleteData().
    /// Invoked by the client thread. If you call Disconnect() here, the client gives up, and
    /// InitTcpClient() returns false.
    virtual void  OnConnectedToServer() {}
    /// Inheritance usage : override this to be notified if the connection is lost.
    /// Invoked by the client thread if the server closed the connection or an error occurred,
    /// but not if you called Disconnect(). To connect again, use SetAutoReconnect(), or another
    /// thread : without SetAutoReconnect(), this one ends after the callback has returned.
    virtual void  OnDisconnectedFromServer() {}; 
};
} //namaspace
#endif
