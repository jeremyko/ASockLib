#ifndef ASOCKTCPSERVER_HPP
#define ASOCKTCPSERVER_HPP

#if defined __APPLE__ || defined __linux__
#include "asock/internal/asock_nix_server.hpp"
#elif defined(WIN32) || defined(_WIN32)
#include "asock/internal/asock_win_server.hpp"
#endif

namespace asock {
/// TCP server.
class ASockTcpServer: public ASockServerBase {
public :
    /// @cond INTERNAL
    virtual ~ASockTcpServer(){}
    /// @endcond
    //-------------------------------------------------------------------------
    /// Starts the server and returns, the callbacks are invoked by its own threads.
    /// Set the callbacks and the options before.
    /// Linux, macOS : SIGPIPE is ignored in the whole process from now on.
    ///  - If you know the maximum data size you will be sending and receiving in advance,
    ///    it is better to allocate a buffer large enough to match that.
    ///  - If you do not know the size in advance or if it exceeds the buffer,
    ///    dynamic memory allocation occurs internally.
    ///
    /// @param bind_ip       IPv4 or IPv6 address, for example "127.0.0.1" or "::1".
    ///        "0.0.0.0" : all interfaces, IPv4 only. "::" : all interfaces, IPv6 and IPv4
    /// @param bind_port     port to listen on
    /// @param max_data_len  initial size of the receive buffer of each connection, including
    ///        the 4 byte header
    /// @param max_event     Linux, macOS : how many events a server thread takes from the
    ///        system at once. Windows : how many connections are prepared in advance.
    ///        This does not limit the number of clients.
    /// @return false if it is already running or can not listen, see GetLastErrMsg()
    bool  RunTcpServer(const char* bind_ip, int bind_port,
                       size_t max_data_len=asock::DEFAULT_BUFFER_SIZE,
                       size_t max_event=asock::DEFAULT_MAX_EVENT) {
        server_ip_ = bind_ip ;
        server_port_ = bind_port ;
        max_event_ = max_event ;
        if(max_event_==0) {
            err_msg_="max event is 0";
            return false;
        }
        SetUsage();
        if(!SetBufferCapacity(max_data_len)) {
            return false;
        }
        return RunServer();
    }
 
    /// @cond INTERNAL
    void SetUsage() override {
        sock_usage_ = SOCK_USAGE_TCP_SERVER;
    }
    /// @endcond
};
} //namespace
#endif
