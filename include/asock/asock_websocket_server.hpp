#ifndef ASOCKWEBSOCKETSERVER_HPP
#define ASOCKWEBSOCKETSERVER_HPP

#include "internal/asock_websocket.hpp"

namespace asock {
////////////////////////////////////////////////////////////////////////////////
/// A WebSocket server (ws://) : the scripts of web pages can connect to it.
/// See ASockWebSocketServerBase for sending and for the callbacks.
class ASockWebSocketServer: public ASockWebSocketServerBase<ASockTcpServer> {
public :
    //-------------------------------------------------------------------------
    /// Starts the server and returns, the callbacks are invoked by its own threads.
    /// Set the callbacks and the options before.
    /// Linux, macOS : SIGPIPE is ignored in the whole process from now on.
    /// @param bind_ip       IPv4 or IPv6 address, for example "127.0.0.1" or "::1".
    ///        "0.0.0.0" : all interfaces, IPv4 only. "::" : all interfaces, IPv6 and IPv4
    /// @param bind_port     port to listen on
    /// @param max_data_len  size of the receive buffer of each connection. Messages may be larger,
    ///        see SetMaxPacketLen().
    /// @param max_event     Linux, macOS : how many events a server thread takes from the
    ///        system at once. Windows : how many connections are prepared in advance.
    ///        This does not limit the number of clients.
    /// @return false if it is already running or can not listen, see GetLastErrMsg()
    bool  RunWebSocketServer(const char* bind_ip, int bind_port,
                             size_t max_data_len=asock::DEFAULT_BUFFER_SIZE,
                             size_t max_event=asock::DEFAULT_MAX_EVENT) {
        return RunTcpServer(bind_ip, bind_port, max_data_len, max_event);
    }

private :
    /// @cond INTERNAL
    using ASockTcpServer::RunTcpServer; // use RunWebSocketServer()
    /// @endcond
};
} //namespace
#endif
