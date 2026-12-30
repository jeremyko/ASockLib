#ifndef ASOCKUDPCLIENT_HPP
#define ASOCKUDPCLIENT_HPP

#if defined __APPLE__ || defined __linux__
#include "asock/internal/asock_nix_client.hpp"
#elif defined(WIN32) || defined(_WIN32)
#include "asock/internal/asock_win_client.hpp"
#endif

namespace asock {
/// UDP client.
class ASockUdpClient: public ASockClientBase {
public :
    /// @cond INTERNAL
    virtual ~ASockUdpClient(){}
    /// @endcond
    /// Prepares sending to and receiving from the server.
    /// Set the callbacks and the options before.
    /// UDP has no connection : this also succeeds if no server is there.
    /// In case of UDP, you need to know the maximum receivable size in advance and allocate a buffer.
    /// @param server_ip     host name (for example "chat.example.com"), IPv4 or IPv6 address.
    ///        If a name has several addresses, the first IPv4 one is used. Looking up a name may
    ///        take up to 10 seconds.
    /// @param server_port   port of the server
    /// @param max_data_len  the largest datagram that can be received : your data and the 4 byte
    ///        header. Larger ones are dropped.
    /// @return false if it failed, see GetLastErrMsg()
    bool InitUdpClient(const char* server_ip, unsigned short server_port, size_t  max_data_len) {

        if(is_raw_mode_) {
            err_msg_ = "error [udp does not support the raw mode]";
            return false;
        }
#if defined __APPLE__ || defined __linux__
        if(IsConnected()) {
            return true;
        }
        if(!PrepareConnect()) {
            return false;
        }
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
        SetUsage();
        server_ip_   = server_ip ;
        server_port_ = server_port;
        is_connected_ = false;
        if(!InitWinsock()) {
            return false;
        }
        if(!SetBufferCapacity(max_data_len) ) {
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
        sock_usage_ = SOCK_USAGE_UDP_CLIENT;
    }
    /// @endcond
};
} //namespace
#endif
