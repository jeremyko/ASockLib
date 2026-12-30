#ifndef ASOCKUDPSERVER_HPP
#define ASOCKUDPSERVER_HPP

#if defined __APPLE__ || defined __linux__
#include "asock/internal/asock_nix_server.hpp"
#elif defined(WIN32) || defined(_WIN32)
#include "asock/internal/asock_win_server.hpp"
#endif

namespace asock {
/// UDP server.
/// There are no connections : use only SendData() within the receive callback.
class ASockUdpServer: public ASockServerBase {
public :
    /// @cond INTERNAL
    virtual ~ASockUdpServer(){}
    /// @endcond
    /// Starts the server and returns, the callbacks are invoked by its own thread.
    /// Set the callbacks and the options before.
    /// Linux, macOS : SIGPIPE is ignored in the whole process from now on.
    /// In case of UDP, you need to know the maximum receivable size in advance
    /// and allocate a buffer.
    /// @param bind_ip       IPv4 or IPv6 address, for example "127.0.0.1" or "::1".
    ///        "0.0.0.0" : all interfaces, IPv4 only. "::" : all interfaces, IPv6 and IPv4
    /// @param bind_port     port to receive on
    /// @param max_data_len  the largest datagram that can be received : your data and the 4 byte
    ///        header. Larger ones are dropped.
    /// @param max_event     Linux, macOS : how many events a server thread takes from the
    ///        system at once. Windows : how many connections are prepared in advance.
    ///        This does not limit the number of clients.
    /// @return false if it is already running or can not bind, see GetLastErrMsg()
    bool RunUdpServer(const char* bind_ip, size_t bind_port, size_t max_data_len,
                      size_t max_event=asock::DEFAULT_MAX_EVENT) {
        if(is_raw_mode_) {
            err_msg_ = "error [udp does not support the raw mode]";
            return false;
        }
        SetUsage();
        server_ip_ = bind_ip;
        server_port_ = (int)bind_port;
        max_event_ = max_event;
        if(max_event_==0) {
            err_msg_="max event is 0";
            return false;
        }
        if(!SetBufferCapacity(max_data_len)) {
            return false;
        }
        return RunServer();
    }

    /// @cond INTERNAL
    void SetUsage() override {
        sock_usage_ = SOCK_USAGE_UDP_SERVER  ;
    }
    /// @endcond
};
} //namespace
#endif
