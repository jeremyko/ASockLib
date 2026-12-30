# WebSocket server

With `ASockWebSocketServer`, a web page can connect directly to your program, without a web
server or a plugin in between. Both sides can send at any time.

```cpp
#include "asock/asock_websocket_server.hpp"

class ChatServer : public asock::ASockWebSocketServer {
    // called once for every complete message
    bool OnRecvedCompleteData(asock::Context*,
                              const char* const data_ptr, size_t len) override {
        SendTextToAll(data_ptr, len); // to every client that is connected
        return true;
    }
};

ChatServer server;
server.RunWebSocketServer("127.0.0.1", 9990);
```

The script of the web page:

```js
const socket = new WebSocket("ws://127.0.0.1:9990");
socket.onopen = () => socket.send("hello");
socket.onmessage = (event) => console.log(event.data);
```

| Where | Text (UTF-8) | Binary |
|---|---|---|
| within a callback of this client | `SendText()` | `SendBinary()` |
| later or in another thread | `SendTextById()` | `SendBinaryById()` |
| to all clients, from anywhere | `SendTextToAll()` | `SendBinaryToAll()` |

- `IsTextMessage()` tells which kind of message `OnRecvedCompleteData()` was given.
- A text must be UTF-8, otherwise it is not sent and `false` is returned. Text in another
  encoding, such as CP949, must be converted before.
- `OnClientConnected()` is called after the handshake of WebSocket is completed. Clients that do
  not complete it within 10 seconds are disconnected.
- `CloseWebSocketById(id, code, reason)` closes a connection after everything was sent. The
  browser gets the code and the reason.
- Pings of a client are answered automatically. `SendPingById()` sends one, and `OnRecvedPong()`
  is called for the answer. Many proxies close a connection on which nothing is sent for about a
  minute.
- The limits, `OnSendReady()` and `SetSendBatching()` work as usual. Files can not be sent.

**Check who connects.** A browser allows every web page to connect to your server, also to one
that listens only on 127.0.0.1. `OnWebSocketRequest()` is called before a connection is accepted:

```cpp
bool OnWebSocketRequest(asock::Context*,
                        const asock::WebSocketRequest& request) override {
    // request.path, for example "/chat?room=1", and request.GetHeader("Cookie") are there too
    return request.GetHeader("Origin") == "https://www.example.com"; // false : refused (403)
}
```

A page that was loaded with `https://` can usually connect only with `wss://`. That is the same
with TLS, see [Encryption](tls.md) for the certificate and the build:

```cpp
#include "asock/asock_tls_websocket_server.hpp"

asock::TlsServerOptions options;
options.cert_file = "fullchain.pem";
options.key_file  = "privkey.pem";

asock::ASockTlsWebSocketServer server;
server.RunTlsWebSocketServer("0.0.0.0", 9990, options);
```

Tested with the [Autobahn Testsuite](https://github.com/crossbario/autobahn-testsuite): no failed
case on Windows and Linux (without the cases for compression and performance).

Not supported: compression (`permessage-deflate`, clients then send uncompressed), and answering
ordinary HTTP requests on the same port. The
[sample](https://github.com/jeremyko/ASockLib/blob/master/sample/readme.md#websocket-sample-server_websocket_inh) is a small chat with its web page.
