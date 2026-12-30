#ifndef ASOCKTLSWEBSOCKETCLIENT_HPP
#define ASOCKTLSWEBSOCKETCLIENT_HPP

#include "asock_tls_client.hpp"
#include "internal/asock_websocket_client.hpp"

namespace asock {
////////////////////////////////////////////////////////////////////////////////
/// A WebSocket client that encrypts everything (wss://). Needs OpenSSL 3.0 or later.
/// See ASockWebSocketClientBase for sending and for the callbacks.
class ASockTlsWebSocketClient: public ASockWebSocketClientBase<ASockTlsClient> {
public :
    //-------------------------------------------------------------------------
    /// Connects to the server like ASockTlsClient::InitTlsClient(), then performs the handshake of
    /// WebSocket. Returns true after the certificate of the server was verified and the server has
    /// accepted it. There is no fallback to unencrypted data.
    /// Set the callbacks and the options before.
    /// @param url                   for example "wss://chat.example.com/room?id=1". Without a
    ///        port, 443 is used. What is not ASCII must be percent-encoded.
    /// @param options               how the server is verified. If TlsClientOptions::server_name is
    ///        empty, the certificate must contain the host of the url.
    /// @param connect_timeout_secs  give up after this time, includes looking up the host name and
    ///        both handshakes
    /// @param max_data_len          size of the receive buffer. Messages may be larger, see
    ///        SetMaxPacketLen().
    /// @return true if connected, also if it already was. Otherwise see GetLastErrMsg() : if the
    ///         server has refused it, this contains the answer, for example
    ///         "HTTP/1.1 401 Unauthorized".
    bool InitTlsWebSocketClient(const std::string& url,
                                const TlsClientOptions& options=TlsClientOptions(),
                                int connect_timeout_secs=10,
                                size_t max_data_len=asock::DEFAULT_BUFFER_SIZE) {
        if(IsConnected()) {
            return true;
        }
        return SetUrl(url, true) &&
               InitTlsClient(url_.host.c_str(), static_cast<unsigned short>(url_.port), options,
                             connect_timeout_secs, max_data_len);
    }

private :
    /// @cond INTERNAL
    using ASockTlsClient::InitTlsClient; // use InitTlsWebSocketClient()
    /// @endcond
};
} //namespace
#endif
