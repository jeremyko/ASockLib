#ifndef ASOCKTLSWEBSOCKETSERVER_HPP
#define ASOCKTLSWEBSOCKETSERVER_HPP

#include "asock_tls_server.hpp"
#include "internal/asock_websocket.hpp"

namespace asock {
////////////////////////////////////////////////////////////////////////////////
/// A WebSocket server that encrypts everything (wss://). Needs OpenSSL 3.0 or later.
/// Web pages that are loaded with https can usually connect only to such a server.
/// See ASockWebSocketServerBase for sending and for the callbacks.
class ASockTlsWebSocketServer: public ASockWebSocketServerBase<ASockTlsServer> {
public :
    //-------------------------------------------------------------------------
    /// Starts the server like ASockWebSocketServer::RunWebSocketServer().
    /// Returns false if the certificate or the private key is not usable, too.
    /// The files are read only here : run the server again to use a new certificate.
    /// @param bind_ip       IPv4 or IPv6 address, for example "127.0.0.1" or "::1".
    ///        "0.0.0.0" : all interfaces, IPv4 only. "::" : all interfaces, IPv6 and IPv4
    /// @param bind_port     port to listen on
    /// @param options       the certificate of the server. handshake_timeout_secs also applies to
    ///        the handshake of WebSocket, which follows.
    /// @param max_data_len  size of the receive buffer of each connection. Messages may be larger,
    ///        see SetMaxPacketLen().
    /// @param max_event     Linux, macOS : how many events a server thread takes from the
    ///        system at once. Windows : how many connections are prepared in advance.
    ///        This does not limit the number of clients.
    /// @return false if it is already running or can not be started, see GetLastErrMsg()
    bool  RunTlsWebSocketServer(const char* bind_ip, int bind_port,
                                const TlsServerOptions& options,
                                size_t max_data_len=asock::DEFAULT_BUFFER_SIZE,
                                size_t max_event=asock::DEFAULT_MAX_EVENT) {
        return RunTlsServer(bind_ip, bind_port, options, max_data_len, max_event);
    }

private :
    /// @cond INTERNAL
    using ASockTlsServer::RunTlsServer; // use RunTlsWebSocketServer()
    /// @endcond
};
} //namespace
#endif
