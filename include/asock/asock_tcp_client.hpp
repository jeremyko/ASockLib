#ifndef ASOCKTCPCLIENT_HPP
#define ASOCKTCPCLIENT_HPP

#if defined __APPLE__ || defined __linux__
#include "asock/internal/asock_nix_client.hpp"
#elif defined(WIN32) || defined(_WIN32)
#include "asock/internal/asock_win_client.hpp"
#endif

namespace asock {
/// TCP client.
class ASockTcpClient: public ASockClientBase {
public :
    //-------------------------------------------------------------------------
    /// Connects to the server, waits until it is connected.
    /// Set the callbacks and the options before.
    ///  - If you know the maximum data size you will be sending and receiving in advance,
    ///    it is better to allocate a buffer large enough to match that.
    ///  - If you do not know the size in advance or if it exceeds the buffer,
    ///    dynamic memory allocation occurs internally.
    ///
    /// @param server_ip             host name (for example "chat.example.com"), IPv4 or IPv6
    ///        address. If a name has several addresses, the one that answers first is used.
    /// @param server_port           port of the server
    /// @param connect_timeout_secs  give up after this time, includes looking up the host name
    /// @param max_data_len          initial size of the receive buffer, including the 4 byte header
    /// @return true if connected, also if it already was. Otherwise see GetLastErrMsg().
    bool InitTcpClient(const char* server_ip, unsigned short server_port,
                       int connect_timeout_secs=10,
                       size_t max_data_len = asock::DEFAULT_BUFFER_SIZE) {

#if defined __APPLE__ || defined __linux__
        if(IsConnected()) {
            return true;
        }
        if(!PrepareConnect()) {
            return false;
        }
        connect_timeout_secs_ = connect_timeout_secs;
        SetUsage();
        if(!SetBufferCapacity(max_data_len) ) {
            return false;
        }
        server_ip_   = server_ip ;
        server_port_ = server_port;
        return ConnectToServer();
#elif WIN32
        if(IsConnected()) {
            return true;
        }
        if(!PrepareConnect()) {
            return false;
        }
        server_ip_   = server_ip ;
        server_port_ = server_port;
        is_connected_ = false;
        if(!InitWinsock()) {
            return false;
        }
        connect_timeout_secs_ = connect_timeout_secs;
        SetUsage();
        if (!SetBufferCapacity(max_data_len)) {
            return false;
        }
        client_ctx_.per_recv_io_ctx = new (std::nothrow) PER_IO_DATA;
        if (client_ctx_.per_recv_io_ctx == nullptr) {
            ASOCK_DBG_ELOG("mem alloc failed");
            return false;
        }
        return ConnectToServer();
#endif
    }

    /// @cond INTERNAL
    void SetUsage() override {
        sock_usage_ = SOCK_USAGE_TCP_CLIENT  ;
    }
    /// @endcond
};
} //namespace
#endif
