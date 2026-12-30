# ASockLib

**A portable C++11 header-only library for exchanging messages and files over TCP, UDP and Unix domain sockets.**

You send a message, and the callback of the other side gets the whole message. ASock does the
rest: splitting the byte stream into messages, waiting when the peer is slow, and sending from
any thread. The same code works on Linux, macOS and Windows, and they can talk to each other.

To communicate with a program that uses another library, see [Wire format](#wire-format). For
protocols like HTTP, see [Raw mode](#raw-mode-tcp-tls-ipc). For web pages, see
[WebSocket server](#websocket-server). To connect to a WebSocket server, see
[WebSocket client](#websocket-client).

## Features

- Supports TCP, UDP and Unix Domain Socket(UDS).
- Supports TLS for TCP (optional, needs OpenSSL).
- Host names, IPv4 and IPv6.
- Sends files of any size (TCP, TLS, UDS).
- Streams large data with little memory: `OnSendReady()` tells you when to send more (TCP, TLS, UDS).
- Raw mode for other protocols such as HTTP or Redis: only your bytes are sent (TCP, TLS, UDS).
  Messages with a delimiter or a length field are put together for you.
- WebSocket server: the scripts of web pages can connect to your program (`ws://`, and `wss://` with TLS).
- WebSocket client: your program can connect to any WebSocket server (`ws://`, and `wss://` with TLS).
- Clients can connect again by themselves if the connection is lost (TCP, TLS, UDS).
- Socket options such as keep alive and `TCP_NODELAY`, with the same functions on all systems.
- One callback for all errors, for your own log: `OnError()` also tells which client it was.
- It performs buffering internally(TCP,UDS).
- When all user data is received, the user-specified callback is called.
- No repeat send calls until all are sent. When send returns
WSAEWOULDBLOCK / EWOULDBLOCK / EAGAIN, It will be added to the queue and sent later.
- Composition or Inheritance class usage.
- Using epoll (linux), kqueue (macOS) and winsock (windows).
- No additional dependencies required (except for TLS).

The functions are described in the headers, and [docs/internals.md](docs/internals.md)
explains how asock works inside. `doxygen docs/Doxyfile` creates HTML pages in `out/docs/html`.

## Example: TCP echo

The server:

```cpp
#include <iostream>
#include "asock/asock_tcp_server.hpp"

class EchoServer : public asock::ASockTcpServer {
    // called once for every complete message
    bool OnRecvedCompleteData(asock::Context* context_ptr,
                              const char* const data_ptr, size_t len) override {
        std::cout << "received: " << std::string(data_ptr, len) << "\n";
        return SendData(context_ptr, data_ptr, len); // send it back
    }
};

int main() {
    EchoServer server;
    if (!server.RunTcpServer("127.0.0.1", 9990)) { // returns immediately
        std::cerr << server.GetLastErrMsg() << "\n";
        return 1;
    }
    std::cout << "press Enter to stop\n";
    std::cin.get();
    server.StopServer();
    return 0;
}
```

The client:

```cpp
#include <iostream>
#include "asock/asock_tcp_client.hpp"

class EchoClient : public asock::ASockTcpClient {
    bool OnRecvedCompleteData(asock::Context*,
                              const char* const data_ptr, size_t len) override {
        std::cout << "answer: " << std::string(data_ptr, len) << "\n";
        return true;
    }
    void OnDisconnectedFromServer() override {
        std::cout << "the server closed the connection\n";
    }
};

int main() {
    EchoClient client;
    if (!client.InitTcpClient("127.0.0.1", 9990)) {
        std::cerr << client.GetLastErrMsg() << "\n";
        return 1;
    }
    std::string line; // every line is one message
    while (std::getline(std::cin, line)) {
        if (!client.SendToServer(line.data(), line.size())) {
            std::cerr << client.GetLastErrMsg() << "\n";
            break;
        }
    }
    client.Disconnect();
    return 0;
}
```

You can also use the classes without inheritance:

```cpp
asock::ASockTcpServer server;
server.SetCbOnRecvedCompletePacket(
    [&server](asock::Context* context_ptr, const char* const data_ptr, size_t len) {
        return server.SendData(context_ptr, data_ptr, len);
    });
```

The [sample](sample/readme.md) folder has complete programs for TCP, TLS, UDP, UDS, files and
streaming.

## Install and use asock in your project

- ### Option 1: Including the source code directly in your project  

  This is a header-only library, so you can just add the asock folder
  to your project include directory.

  ```
  cp -r asock your_include_path/.
  ```
  
- ### Option 2: Using CMake FetchContent  

  Add below code to your CMake file

  ```
  include(FetchContent)
  fetchcontent_declare(
      asock
      GIT_REPOSITORY https://github.com/jeremyko/ASockLib
      GIT_TAG        d88801089a4336c19bab6b67acabbffb523c5ec5 #2.4.0
  )
  fetchcontent_makeavailable(asock)
  ```
  
- ### Option 3: Using [vcpkg](https://github.com/microsoft/vcpkg)

  ```
  vcpkg install asock
  ```
  
- ### Option 4: Installing locally using CMake

  The test code has a [googletest](https://github.com/google/googletest) dependency.
  If you are simply installing asock, no test code compilation is required.
  The sample code has no dependencies (except for TLS), but is not required for asock installation.
  That's why `DJEREMYKO_ASOCK_BUILD_TESTS=OFF`
  and `-DJEREMYKO_ASOCK_BUILD_SAMPLES=OFF` are used.

  ```
  mkdir build
  cd build
  cmake .. -DJEREMYKO_ASOCK_BUILD_TESTS=OFF -DJEREMYKO_ASOCK_BUILD_SAMPLES=OFF
  sudo make install
  ```

  ### Once installed with the option 2,3,4, you can use asock using cmake like this: 

  ```
  find_package(asock CONFIG REQUIRED)
  target_link_libraries(yours PRIVATE asock::asock)
  ```

## Host names and IP addresses

Clients accept a host name, an IPv4 or an IPv6 address:

```cpp
client.InitTcpClient("chat.example.com", 9990);
client.InitTcpClient("192.168.0.5", 9990);
client.InitTcpClient("2001:db8::5", 9990);
```

- A name can have several addresses. If the first one does not answer within 0.25 seconds, the
  next one is tried too, and the first connection that succeeds is used.
- The timeout of `InitTcpClient()` and `InitTlsClient()` includes looking up the name.
- UDP cannot know whether an address answers. `InitUdpClient()` uses the first IPv4 address of
  the name, or an IPv6 one if there is no other.

Servers need an IP address, it decides who can connect:

| Address | Clients |
|---|---|
| `"127.0.0.1"`, `"::1"` | only programs on the same computer |
| `"0.0.0.0"` | IPv4, all network interfaces |
| `"::"` | IPv6 and IPv4, all network interfaces |

On Windows, one server with `"::"` and another one with `"0.0.0.0"` can use the same port
without an error. Only one of them then gets the IPv4 clients, so do not start both.

A server can ask who the client is, for example to write a log or to block an address:

```cpp
void OnClientConnected(asock::Context* context_ptr) override {
    std::string ip;
    int port = 0;
    if (GetClientAddress(context_ptr, &ip, &port)) {
        std::cout << ip << " port " << port << "\n"; // 192.168.0.5 port 50123
    }
}
```

- It works in all callbacks of a TCP, TLS, WebSocket or UDP server, also in
  `OnClientDisconnected()`. For UDP, it is the sender of the packet.
- An IPv4 client is always shown like `192.168.0.5`, also by a server with `"::"`.
- Behind a reverse proxy, this is the address of the proxy.

## Wire format

ASock adds a 4 byte header in front of your data when it sends a packet (TCP, UDP, IPC), and
removes it when it receives one. The header is the length of your data as an unsigned integer,
most significant byte first (big endian). It is the same on all platforms.

```
"hello"  ->  00 00 00 05  68 65 6c 6c 6f
```

A program that uses another library must send this header too, and expect it when it receives.
If it can not do that, use the raw mode.

## Raw mode (TCP, TLS, IPC)

`SetRawMode(true)` turns the header off: ASock sends exactly your bytes, and gives you the
received bytes as they are. Use it to communicate with programs that do not know ASock, for
example to write an HTTP server or a Redis client. It is off by default.

A message can arrive in several pieces, or together with the next one. You decide where a
message ends, and return how many bytes you have used:

```cpp
class LineServer : public asock::ASockTcpServer {
  public:
    LineServer() { SetRawMode(true); } // before running the server
  private:
    // in this protocol, every message ends with a newline
    size_t OnRecvedRawData(asock::Context* context_ptr,
                           const char* const data_ptr, size_t len) override {
        const void* end = std::memchr(data_ptr, '\n', len);
        if (end == nullptr) {
            return 0; // not complete : called again when more data has arrived
        }
        const size_t line_len = static_cast<const char*>(end) - data_ptr + 1;
        SendData(context_ptr, data_ptr, line_len); // send it back
        return line_len; // called again at once if more data is left
    }
};
```

Complete programs: [server_tcp_http.cpp](sample/server_tcp_http.cpp), [client_tcp_redis.cpp](sample/client_tcp_redis.cpp).

- **If both sides use ASock, call `SetRawMode(true)` on both.** ASock does not detect a
  difference: one side would treat the header as data, or the first 4 bytes of the data as a
  length.
- You always get all bytes that you did not use yet, in one piece. If `SetMaxPacketLen()` bytes
  (64MB by default) or more are left, the connection is closed. So choose a lower limit for a
  server, and use large data piece by piece instead of waiting for all of it.
- `context_ptr->user_data` is for you, for example for the state of your parser. Each connection
  has its own, and ASock releases it when the connection is closed:

  ```cpp
  void OnClientConnected(asock::Context* context_ptr) override {
      context_ptr->user_data = std::make_shared<MyState>();
  }
  // in the other callbacks of this connection
  MyState* state = static_cast<MyState*>(context_ptr->user_data.get());
  ```

- Send a message with one `SendData()` call. If you send its header and its body with two calls,
  the system may delay the second one. `SetSendBatching(true)` and `SetTcpNoDelay(true)` avoid
  that too.
- To close the connection after the last answer, use `DisconnectAfterSendById()`.
- Without inheritance, use `SetCbOnRecvedRawData()`.
- TLS, `SendDataById()`, `OnSendReady()` and the limits work as usual. Files can not be sent, and
  UDP is not supported.

### Let ASock find the end of a message

Many protocols use one of two simple formats. For these, one call replaces `SetRawMode(true)`, and
you get complete messages in `OnRecvedCompleteData()`, like without the raw mode:

```cpp
class LineServer : public asock::ASockTcpServer {
  public:
    LineServer() { SetPacketDelimiter("\n"); } // before running the server
  private:
    // invoked once for every line, without the newline
    bool OnRecvedCompleteData(asock::Context* context_ptr,
                              const char* const data_ptr, size_t len) override {
        const std::string answer = std::string(data_ptr, len) + "\n"; // send it back
        return SendData(context_ptr, answer.data(), answer.length());
    }
};
```

| Every message | Call | You get |
|---|---|---|
| ends with the same bytes | `SetPacketDelimiter("\r\n")` | the message without these bytes |
| contains its length at the same position | `SetPacketLengthField(field)` | the whole message, with its header |

`asock::PacketLengthField` describes where the length is and what it counts:

```cpp
asock::PacketLengthField field;
field.offset = 4; // Modbus TCP : the length is behind the first 4 bytes,
field.size   = 2; // and has 2 bytes. It counts everything behind it.
server.SetPacketLengthField(field);
```

| Member | Default | Meaning |
|---|---|---|
| `offset` | 0 | how many bytes are in front of the length field |
| `size` | 4 | the size of the length field, 1 to 4 bytes |
| `is_little_endian` | `false` | `true`: the least significant byte is the first one |
| `uncounted_len` | `offset + size` | how many bytes of the message the length does not count |

Set `uncounted_len` only if the length does not count exactly what is behind it:

| Protocol | Settings |
|---|---|
| Kafka | the defaults |
| DNS over TCP | `size = 2` |
| MongoDB: the length counts the whole message | `is_little_endian = true`, `uncounted_len = 0` |
| MySQL: a sequence number follows, it is not counted | `size = 3`, `is_little_endian = true`, `uncounted_len = 4` |

- All messages of a connection must have this format, from the first byte. A PostgreSQL client, for
  example, begins with a different message: such a server needs `OnRecvedRawData()`.
- What you send is not changed: add the delimiter or the header yourself.
- The connection is closed if a message is larger than `SetMaxPacketLen()`, or if its length is
  invalid.
- For other formats, such as HTTP, Redis or MQTT, use `OnRecvedRawData()`. For WebSocket, there are
  the following server and client.

## WebSocket server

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
with TLS, see [Encryption](#encryption-tls) for the certificate and the build:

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
[sample](sample/readme.md#websocket-sample-server_websocket_inh) is a small chat with its web page.

## WebSocket client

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
client.SetAutoReconnect(1000, 30000); // see "Connecting again"
if (!client.InitWebSocketClient("ws://127.0.0.1:9990/prices?id=1")) {
    std::cerr << client.GetLastErrMsg() << "\n";
}
```

Most servers on the internet need `wss://`. That is the same with TLS, see
[Encryption](#encryption-tls) for the build and for the certificates. By default, the certificate of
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
[sample](sample/readme.md#websocket-sample-server_websocket_inh) takes part in the chat of the
server above.

## Encryption (TLS)

`ASockTlsServer` and `ASockTlsClient` work like the TCP classes, but encrypt everything,
and the client verifies that it is connected to the right server. They need
[OpenSSL](https://www.openssl.org) 3.0 or later, see [Building with TLS](#building-with-tls).

```cpp
#include "asock/asock_tls_server.hpp"

asock::TlsServerOptions tls;
tls.cert_file = "cert.pem"; // the certificate, followed by the intermediate ones
tls.key_file  = "key.pem";  // its private key, without a passphrase

asock::ASockTlsServer server;
if (!server.RunTlsServer("0.0.0.0", 9990, tls)) {
    std::cerr << server.GetLastErrMsg() << "\n"; // for example : the key is not usable
}
```

```cpp
#include "asock/asock_tls_client.hpp"

asock::TlsClientOptions tls;
tls.ca_file = "ca.pem"; // leave it empty to use the CAs that the system trusts

asock::ASockTlsClient client; // the certificate of the server must contain this name :
if (!client.InitTlsClient("chat.example.com", 9990, tls)) {
    std::cerr << client.GetLastErrMsg() << "\n"; // for example : hostname mismatch
}
```

Sending, the callbacks and all other functions are the same as for TCP.
Complete programs: [server_tls_inh.cpp](sample/server_tls_inh.cpp), [client_tls_inh.cpp](sample/client_tls_inh.cpp).

- `InitTlsClient()` returns `true` after the certificate was verified. There is no fallback
  to unencrypted data.
- `OnClientConnected()` is called after the TLS handshake is completed. Clients that do not
  complete it within 10 seconds (`tls.handshake_timeout_secs`) are disconnected, and no
  callback is called for them.
- TLS 1.2 and 1.3 are supported. Client certificates (mTLS) are not.
- The files are read by `RunTlsServer()`. To use a renewed certificate, stop the server and
  run it again.
- `tls.is_verify_server = false` turns the verification off. Anyone can then pretend to be
  your server: use it only for tests.

### Building with TLS

**1. Install OpenSSL 3.0 or later** (headers and libraries)

| OS | Command | CMake option |
|---|---|---|
| Ubuntu 22.04+, Debian 12+ | `sudo apt install libssl-dev` | |
| Fedora, RHEL 9+ | `sudo dnf install openssl-devel` | |
| macOS | `brew install openssl` | `-DOPENSSL_ROOT_DIR="$(brew --prefix openssl)"` |
| Windows | `vcpkg install openssl:x64-windows` | `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake` |

If CMake prints `Could NOT find OpenSSL`, check the option in the last column.
Older systems such as Ubuntu 20.04 only have OpenSSL 1.1.1, which is not supported.

**2. Link `asock::tls`**, it also links OpenSSL

With an installed asock (option 4):

```
find_package(asock CONFIG REQUIRED COMPONENTS tls)
target_link_libraries(yours PRIVATE asock::tls)
```

With FetchContent (option 2):

```
set(JEREMYKO_ASOCK_TLS ON CACHE BOOL "" FORCE) # before fetchcontent_makeavailable
target_link_libraries(yours PRIVATE asock::tls)
```

If you copied the headers (option 1), link OpenSSL yourself: `-lssl -lcrypto`

### Certificates

- All files are PEM. `cert_file` must contain the full chain (certbot: `fullchain.pem`).
- `ca_file` empty: the trust store of the system is used. Set it only for a private CA, it
  then replaces the trust store.
- The certificate of the server must contain the host name or IP address that is given to
  `InitTlsClient()`. If it contains another one, set `server_name` to that, for example to
  connect to `"10.0.0.5"` with a certificate for `chat.example.com`.

## Using several CPU cores (TCP, IPC server)

By default, the server uses all CPU cores. The callbacks of different clients run at the
same time, so protect the data that they share. Otherwise it is damaged or the program
crashes:

```cpp
std::atomic<int> total{0};          // not : int total = 0;

std::mutex users_lock;
std::map<uint64_t, User> users;     // every access : std::lock_guard<std::mutex> lock(users_lock);
```

- The callbacks of one client never run at the same time, and its packets stay in order.
- UDP servers always call the callbacks one after another.

**Calling `SetServerThreadCount(n)` is usually unnecessary and not recommended.** (Except in
special cases, most of the logic for handling clients will be executed within callbacks.)
Call it only if one of these is really necessary:

- **Compatibility with existing code** that relies on callbacks being called one after
  another: `SetServerThreadCount(1)`. The callbacks then need no protection from each other,
  but your own threads still do.
- **The callbacks must use only a certain number of CPU cores**, for example in a container
  with a limit of the CPU time (`docker run --cpus=2`, which the server does not notice):
  `SetServerThreadCount(2)`. With 2 or more, protect the shared data as above.

```cpp
asock::ASockTcpServer server;
server.SetServerThreadCount(1);     // before running the server
server.RunTcpServer("127.0.0.1", 9990);
```

## Sending later or from another thread (TCP, IPC server)

Within a callback, use `SendData(context_ptr, ...)` with the `Context*` you were given.

**Do not store that pointer to send data later, after the callback has returned.** After a
connection is closed, the server uses the same `Context` for a new client, so your data
could go to the wrong client.

To send later, store `connection_id` and use `SendDataById()`. The id is unique for every connection and is never used again:

```cpp
void OnClientConnected(asock::Context* context_ptr) override {
    saved_id_ = context_ptr->connection_id;    // uint64_t, 0 means no connection
}

// any thread, any time
if (!server.SendDataById(saved_id_, data_ptr, len)) {
    // that connection is closed (or the data is invalid)
}
```

Debug builds print a warning (once per server) when `SendData(context_ptr, ...)` is called
outside of the callbacks of that connection. It checks calls that are really executed, and
it also reports calls that happen to be safe, for example while you make sure that the
connection is still open. Release builds (`NDEBUG`) do not check. Define
`ASOCK_CHECK_SENDDATA` as `0` or `1` for the whole program to choose it yourself.

Read `connection_id` within a callback. `SendDataById()` is safe even if the client
disconnects or the server stops at the same moment.

## When the peer receives slowly

Data that the system can not take immediately waits in memory, for each connection.
The limit is **64MB per connection** by default. If a packet does not fit, `SendData()`,
`SendDataById()` and `SendToServer()` return `false` and nothing of this packet is sent.
The connection stays open, so you decide: try again in `OnSendReady()`, drop the packet, or
give up.

Usually you only have to check the return value:

```cpp
if (!server.SendDataById(id, data_ptr, len)) {
    // not sent : the client receives too slowly, or the connection is closed
}
```

Optional: change the limit, or react before it is reached.

```cpp
server.SetMaxPendingSendSize(4 * 1024 * 1024); // before RunTcpServer()

size_t waiting = 0;
if (server.GetPendingSendSizeById(id, &waiting) && waiting > 1024 * 1024) {
    // more than 1MB is waiting : for example, skip data that is not important
}
```

To send more than fits, for example a video or the result of a large query, send until a packet
is refused, and go on in `OnSendReady()`. The memory stays below the limit.

```cpp
// a client. A server needs the same for each of its clients.
void SendMore() { // call it once to start, chunk_ is the first chunk
    while (!chunk_.empty()) {
        if (!SendToServer(chunk_.data(), chunk_.size())) {
            return; // OnSendReady() sends the same chunk again
        }
        chunk_ = ReadNextChunk(); // your function, empty : that was all
    }
}
void OnSendReady(asock::Context*) override { SendMore(); }
```

The peer receives normal packets. Begin each one with a byte that tells if it is data or the end.
Complete programs: [server_tcp_stream.cpp](sample/server_tcp_stream.cpp), [client_tcp_stream.cpp](sample/client_tcp_stream.cpp).

- `OnSendReady()` (or `SetCbOnSendReady()`) is invoked once after a packet was refused, as soon
  as not more than half of the limit is waiting. If a large packet is refused although less was
  waiting, it is invoked when nothing is waiting any more. TCP, TLS and IPC only.
- Choose a lower limit if you have many clients: the limit applies to each of them.
- Clients use `client.SetMaxPendingSendSize()` and `client.GetPendingSendSize()`.
- The size is not only your data: ASock adds the memory that it needs to manage each
  waiting packet (up to a few hundred bytes). With many tiny packets, the limit is
  therefore reached long before your data alone is that large.
- If nothing is waiting, a packet is always accepted, even if it is larger than the limit.
- `0` means no limit: the memory grows as long as the peer does not receive.
- Never wait within a callback until the waiting data is sent, it may wait forever: the
  thread that runs your callback usually also has to send this data, and it can only do
  so after your callback has returned. Return from the callback, and check the size
  later, for example in your own thread.

## Sending files (TCP, TLS, IPC)

Servers use `SendFileById()`, clients `SendFileToServer()`. The file is sent in small pieces,
so it is never completely in memory, and you can send packets meanwhile.

```cpp
// the sender, here a client
client.SendFileToServer("logs/app.log"); // returns immediately, the file is sent later

void OnFileSent(asock::Context*, const asock::FileInfo& file, bool is_ok) override {
    // is_ok : the peer has saved the complete file.path
}
```

```cpp
// the receiver, here a server
std::string OnFileOffered(asock::Context*, const asock::FileInfo& file) override {
    if (file.size > MAX_FILE_SIZE) {
        return "";                       // refuse it
    }
    return "received/" + file.name;      // save it here, the folder must exist
}
void OnFileReceived(asock::Context*, const asock::FileInfo& file, bool is_ok) override {
    // is_ok : the complete file is at file.path. Otherwise nothing is left of it.
}
```

Complete programs: [server_tcp_file.cpp](sample/server_tcp_file.cpp), [client_tcp_file.cpp](sample/client_tcp_file.cpp).

- All files are refused unless the receiver implements `OnFileOffered()` (or
  `SetCbOnFileOffered()`).
- Both sides need asock 2.4.0 or later. A former version closes the connection.
- The peer chooses `file.name`. It never contains a folder, but **an existing file with the
  same name is replaced**. Two clients that both send `app.log` would overwrite each other's
  file. To avoid this, return a different folder for each client in `OnFileOffered()`, for
  example `"received/" + user_name + "/" + file.name`. The folders must exist.
- Do not change the file, and do not call `Disconnect()` before `OnFileSent()` was invoked.
- Packets do not wait for files: a packet that you send after a file may arrive before it.
- If the connection is lost, the file is not resumed. Send it again.

## Disconnecting a client (TCP, IPC server)

```cpp
if (!server.SendDataById(id, data_ptr, len)) {
    server.DisconnectById(id); // for example : it receives too slowly
}
```

- It can be called by any thread, also within a callback. It does not wait: the server
  thread closes the connection as soon as a running callback of this client has returned,
  and then calls `OnClientDisconnected()`.
- After the call, `SendData()` fails and no more packets of this client are given to you.
- Data that is still waiting to be sent is dropped. Data sent right before may be lost too
  if the client is still sending. If the last message must arrive, let the client
  disconnect after it received the message, or call `DisconnectAfterSendById()`.
- It returns `false` if that connection is already closed.
- ASock does not disconnect slow clients by itself. Call `DisconnectById()` if you want that.

  ```cpp
  // for example in your own thread, every few seconds
  size_t waiting = 0;
  if (server.GetPendingSendSizeById(id, &waiting) && waiting > 10 * 1024 * 1024) {
      server.DisconnectById(id); // more than 10MB (the limit you set above) is waiting
  }
  ```

- Returning `false` from `OnRecvedCompleteData()` does not disconnect the client.

`DisconnectAfterSendById()` sends everything that is waiting, and closes the connection then:

```cpp
server.SendDataById(id, data_ptr, len);
server.DisconnectAfterSendById(id); // returns immediately
```

- It then waits until the client has closed the connection too, but not longer than 10 seconds.
  After that, `OnClientDisconnected()` is called.
- There is no time limit while data is still waiting, because the client receives slowly. If that
  takes too long, call `DisconnectById()`.

## Send batching (TCP, IPC)

`SetSendBatching(true)` collects the packets you send within the receive callback
and sends them with one system call. It is off by default.

TCP is a stream, so one `recv` can return several packets at once. Without batching,
every answer is sent with its own system call. With batching, the answers to all packets
of one `recv` are sent together. The same applies if you call `SendData()` several times
within one callback.

**Turn it on only if all of these are true:**

- You answer within the receive callback, on the same connection.
- The peer sends many small packets without waiting for each answer (so one `recv` can
  return several packets at once), or you send several small packets within one callback.
- Your callback is short: no database, file access, sleep or waiting.

**Do not use it if:**

- Your callback waits for the peer to react to a packet that it has just sent. The packet
  is sent only after the callback has returned. (Avoid this even without batching.)
- You need `SendData()` to report a broken connection immediately.
  It returns `true` when the packet was collected, not when it was sent.

**When are the collected packets sent?**

- As soon as your callback has returned for every packet that arrived together (in one
  `recv`). ASock does not wait for more packets to arrive, and it does not wait until
  64KB are collected.
- Before that, if the next packet would make the collected data larger than **64KB**
  (65,536 bytes, including the 4 byte header of every packet). This limit is fixed.
- A single packet larger than 64KB is not collected. It is sent immediately, after the
  packets collected before it. The order of the packets never changes.

It works for servers and clients. On a client, only packets sent within its receive
callback are collected. It has no effect if there is only one answer to send at a time,
on packets sent by other threads or to other connections, and on UDP.

```cpp
asock::ASockTcpServer server;
server.SetSendBatching(true);                      // before RunTcpServer()
server.RunTcpServer("127.0.0.1", 9990, 64 * 1024); // room for many packets
```

The receive buffer (the last argument above, 1,404 bytes by default) must hold several
packets, otherwise there is nothing to collect. It is not related to the 64KB limit.
The added delay is at most: packets received at once x duration of your callback.

With 64 byte packets, 100 connections and 32 requests in flight, an echo server was
12.2x (Linux) and 5.4x (Windows) faster. Measure your own case with [bench](bench/README.md).

## Connecting again (TCP, TLS, IPC client)

With `SetAutoReconnect()`, a client connects again by itself if the connection is lost:

```cpp
asock::ASockTcpClient client;
client.SetKeepAlive(30, 5, 3);        // find out that the network was interrupted
client.SetAutoReconnect(1000, 30000); // wait 1 second at first, 30 seconds at most
client.SetCbOnConnectedToServer([&client] {
    const std::string login = "login: me";
    client.SendToServer(login.data(), login.size());
});
if (!client.InitTcpClient("chat.example.com", 9990)) {
    std::cerr << client.GetLastErrMsg() << "\n";
    return 1;
}
```

- **After every try that fails, it waits twice as long** (exponential backoff): 1, 2, 4, 8, 16, and
  then always 30 seconds. The times vary a little, up to a quarter less, so that the clients of a
  server that was restarted do not come all at once. To always wait the same time, use the same
  value twice. It goes on until it succeeds or you call `Disconnect()`.
- **The first connection is not tried again.** If `InitTcpClient()` returns `false`, there may be a
  mistake in the address or the certificate, and you decide what to do.
- **`OnConnectedToServer()` is called every time the client has connected to the server**: for the
  first connection, and again after every reconnect. In the example above, it is the function given
  to `SetCbOnConnectedToServer()`. It is the right place for a login, because every new connection
  needs one.
  - `SendToServer()` fails (returns `false`) if you call it before `OnConnectedToServer()`, or from
    another thread while `OnConnectedToServer()` is still running. So the login is always the first
    message that the server gets.
  - **You must not wait for the answer of the server inside `OnConnectedToServer()`.** It would
    never arrive: the client starts to receive only after `OnConnectedToServer()` has returned. A
    short message like the login can be sent there. The answer is then given to
    `OnRecvedCompleteData()`, like all other messages.
  - You do not have to use it. If there is nothing to do after connecting, leave it out: the client
    connects again anyway.
- **Data that was not sent yet is dropped**, and `SendToServer()` returns `false` while there is no
  connection. ASock can not know what the server has handled already. If a message must arrive, let
  the server confirm it, and send it again if necessary.
- `OnDisconnectedFromServer()` is called every time the connection is lost. Call `Disconnect()`
  there if the client should give up.
- If the network is interrupted, nobody tells the client. [`SetKeepAlive()`](#socket-options) finds
  out.
- Without inheritance, use `SetCbOnConnectedToServer()` and `SetCbOnDisconnectedFromServer()`.

## Socket options

Servers and clients have the same functions. Call them before running the server or connecting the
client. Each side has its own settings.

```cpp
server.SetKeepAlive(30, 5, 3);
server.SetTcpNoDelay(true);
server.SetSocketBufferSize(256 * 1024, 256 * 1024); // for sending, for receiving
server.SetSocketOption(IPPROTO_IP, IP_TOS, 0x10);   // any option of your system
```

- **`SetKeepAlive()` finds out that the peer does not exist any more** (TCP, TLS, WebSocket), for
  example because its computer was turned off. In the example, the system asks the peer when nothing
  was received for 30 seconds, and then every 5 seconds. After 3 questions without an answer, the
  connection is closed and `OnClientDisconnected()` or `OnDisconnectedFromServer()` is called.
  Without this, a server usually needs more than 2 hours, and a client that only receives never
  finds out.
- **`SetTcpNoDelay(true)` sends small packets at once** (TCP, TLS, WebSocket). It helps if you send
  several small packets one after another without waiting for an answer. Otherwise the system may
  wait with a small packet until the peer has confirmed the one before.
- **`SetSocketBufferSize()` is rarely useful.** The system changes the size of the TCP buffers as
  needed, and it may stop doing that if you set them. For UDP, a larger receive buffer helps if
  datagrams get lost because they arrive faster than you handle them.

While they are connected, a client can call the same functions, and a server can change one
connection. The current values can be read too:

```cpp
client.SetTcpNoDelay(true);
server.SetSocketOptionById(id, IPPROTO_TCP, TCP_NODELAY, true);

bool is_on = false;
int size = 0;
client.GetSocketOption(IPPROTO_TCP, TCP_NODELAY, &is_on);
server.GetSocketOptionById(id, SOL_SOCKET, SO_RCVBUF, &size);
```

- If the system does not accept an option, `RunTcpServer()` or `InitTcpClient()` returns `false`, and
  `GetLastErrMsg()` tells which option it is. For example, UDP and IPC have no `TCP_NODELAY`.
- The system may use another buffer size. Linux doubles your value because it also stores its own
  data there, and `GetSocketOption()` returns the doubled one. Linux also has an upper limit:
  `net.core.rmem_max` and `net.core.wmem_max`.
- Use a `bool` to read options that are on or off. As an `int`, "on" is not `1` on every system.
- While data that you sent is not confirmed yet, the keep alive questions are not asked. The system
  then sends the data again, and it can take several minutes until it gives up.
- `SetKeepAlive()` needs Windows 10 version 1709 or later.

## Errors

If a function returns `false`, `GetLastErrMsg()` tells the reason. Everything else happens later,
in the threads of ASock, where no function can return it. `OnError()` tells you about that, for
example why the server has closed a connection. Use it to write the errors to your own log:

```cpp
server.SetCbOnError([](const asock::ErrorInfo& error) {
    if (error.level == asock::EnumErrorLevel::LEVEL_ERROR) {
        std::cerr << "error: " << error.msg << "\n";
    } else {
        std::cerr << "warning: " << error.client_address << " " << error.msg << "\n";
    }
});
```

```
warning: 192.168.0.5:50012 invalid packet header received
warning: 192.168.0.7:41822 tls handshake error [error:0A00009C:SSL routines::http request]
error: accept error [Too many open files]
```

- **`LEVEL_ERROR` concerns the whole server or client**, for example a server that had to stop, or
  one of your callbacks is not used correctly.
- **`LEVEL_WARNING` concerns one client, one packet or one file**, or one try to connect again.
  This is normal on the internet: everybody can send invalid data to a server.
- If a function returns `false`, `OnError()` is not called for that error, so you do not get it
  twice. A problem that goes on, such as too many open files, is reported only once.
- It is not an error if the peer closes the connection. Then only `OnClientDisconnected()` or
  `OnDisconnectedFromServer()` is called. If there was an error, `OnError()` is called before them.
- `error.connection_id` is the id of the client. It is `0` if there is no client, or if your
  callbacks do not know it yet, for example because its TLS handshake failed.
  `error.client_address` tells you who it was in that case too.
- `error.where` is the place in the source code of ASock. Please add it if you report a bug.
- Several threads may call `OnError()` at the same time, and you should not wait in it. You may
  call the functions of the server or the client there.
- Without a callback, only `LEVEL_ERROR` is printed, to `stderr`.
- With inheritance, override `OnError()`. Servers and clients have the same function.

## Benchmark

**Result: [ASock 2.4.0 and Asio 1.38.2](bench/result/asock-2.4.0-asio-1.38.2.md) on Linux and Windows.**

The [bench](bench/README.md) folder compares ASock with [Asio](https://think-async.com/Asio/)
using TCP echo servers. It is not built by default, and it is not required to use asock.
That's why `-DJEREMYKO_ASOCK_BUILD_BENCH=ON` is used.
Asio (`vcpkg install asio`, `apt install libasio-dev` or `brew install asio`) and
Python 3.7+ are required.

```
mkdir build
cd build
cmake .. -DCMAKE_BUILD_TYPE=Release -DJEREMYKO_ASOCK_BUILD_BENCH=ON -DJEREMYKO_ASOCK_BUILD_TESTS=OFF -DJEREMYKO_ASOCK_BUILD_SAMPLES=OFF
cmake --build . --config Release

python ../bench/run_bench.py --bin bench/Release     (Windows)
python3 ../bench/run_bench.py --bin bench            (Linux, macOS)
```

If CMake does not find Asio, add `-DASIO_INCLUDE_DIR=<folder of asio.hpp>`. With vcpkg, add
`-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake`.
See [bench/README.md](bench/README.md) for the options and how to read the result.
