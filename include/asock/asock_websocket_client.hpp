#ifndef ASOCKWEBSOCKETCLIENT_HPP
#define ASOCKWEBSOCKETCLIENT_HPP

#include "internal/asock_websocket_client.hpp"

namespace asock {
////////////////////////////////////////////////////////////////////////////////
/// A WebSocket client (ws://).
/// See ASockWebSocketClientBase for sending and for the callbacks.
class ASockWebSocketClient: public ASockWebSocketClientBase<ASockTcpClient> {
public :
    //-------------------------------------------------------------------------
    /// Connects to the server like ASockTcpClient::InitTcpClient(), then performs the handshake of
    /// WebSocket. Returns true after the server has accepted it.
    /// Set the callbacks and the options before.
    /// @param url                   for example "ws://chat.example.com/room?id=1" or
    ///        "ws://[::1]:9990". Without a port, 80 is used. What is not ASCII must be
    ///        percent-encoded.
    /// @param connect_timeout_secs  give up after this time, includes looking up the host name and
    ///        the handshake
    /// @param max_data_len          size of the receive buffer. Messages may be larger, see
    ///        SetMaxPacketLen().
    /// @return true if connected, also if it already was. Otherwise see GetLastErrMsg() : if the
    ///         server has refused it, this contains the answer, for example
    ///         "HTTP/1.1 401 Unauthorized".
    bool InitWebSocketClient(const std::string& url, int connect_timeout_secs=10,
                             size_t max_data_len=asock::DEFAULT_BUFFER_SIZE) {
        if(IsConnected()) {
            return true;
        }
        return SetUrl(url, false) &&
               InitTcpClient(url_.host.c_str(), static_cast<unsigned short>(url_.port),
                             connect_timeout_secs, max_data_len);
    }

private :
    /// @cond INTERNAL
    using ASockTcpClient::InitTcpClient; // use InitWebSocketClient()
    /// @endcond
};
} //namespace
#endif
