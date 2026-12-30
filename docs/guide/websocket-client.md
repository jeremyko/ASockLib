# WebSocket client

With `ASockWebSocketClient`, your program connects to a WebSocket server, for example to get the
prices of an exchange or the events of a chat service. The server can be made with any library.

```cpp
#include "asock/asock_websocket_client.hpp"

class PriceClient : public asock::ASockWebSocketClient {
    // called for every new connection
    void OnConnectedToServer() override {
        const std::string text = "{\"subscribe\":\"prices\"}";
        SendTextToServer(text.data(), text.length());
    }
    // called once for every complete message
    bool OnRecvedCompleteData(asock::Context*,
                              const char* const data_ptr, size_t len) override {
        std::cout << std::string(data_ptr, len) << "\n";
        return true;
    }
};

PriceClient client;
client.SetAutoPing(30);               // every 30 seconds
client.SetAutoReconnect(1000, 30000); // see "Connections"
if (!client.InitWebSocketClient("ws://127.0.0.1:9990/prices?id=1")) {
    std::cerr << client.GetLastErrMsg() << "\n";
}
```

Most servers on the internet need `wss://`. That is the same with TLS, see
[Encryption](tls.md) for the build and for the certificates. By default, the certificate of
the server is verified with the CAs that the system trusts:

```cpp
#include "asock/asock_tls_websocket_client.hpp"

asock::ASockTlsWebSocketClient client;
client.InitTlsWebSocketClient("wss://www.example.com/prices");
```

- `SendTextToServer()` and `SendBinaryToServer()` send a message, also from other threads. A text
  must be UTF-8. `IsTextMessage()` tells which kind of message `OnRecvedCompleteData()` was given.
- `SetWebSocketHeader("Authorization", "Bearer ...")` adds a header to the request. You can change
  it at any time, the next connection uses it. `SetWebSocketProtocols()` offers subprotocols.
- If the server refuses the connection, `InitWebSocketClient()` returns `false`, and
  `GetLastErrMsg()` contains its answer, for example `HTTP/1.1 401 Unauthorized`.
- `SetAutoPing()` keeps the connection alive, and finds out that it is lost: if nothing has
  arrived until the next ping, the connection is closed.
- `CloseWebSocket(code, reason)` closes the connection after everything was sent.
  `Disconnect()` does it at once.
- In `OnDisconnectedFromServer()`, `GetWebSocketCloseCode()` and `GetWebSocketCloseReason()` tell
  why the server has closed the connection. 1006 means that it was lost.
- The limits, `OnSendReady()` and `SetSendBatching()` work as usual. Files can not be sent.

Tested with the [Autobahn Testsuite](https://github.com/crossbario/autobahn-testsuite) too: no
failed case on Windows and Linux (without the cases for compression).

Not supported: compression (it is not offered to the server), redirects and proxies. The
[sample](https://github.com/jeremyko/ASockLib/blob/master/sample/readme.md#websocket-sample-server_websocket_inh) takes part in the chat of the
sample server.
