# ASockLib

**A versatile, portable C++ socket library: whole messages by default, raw bytes when you need them.**

Header-only C++11: [copy one folder](#add-it-to-your-project) and include it. No library to build,
no dependencies (only TLS needs OpenSSL).

You write the callback. ASock does the rest: TCP buffering (your callback gets whole messages),
event loops, threads, slow clients, reconnecting, TLS and WebSocket.

The same code runs on Linux, macOS and Windows, and they can talk to each other.

This is a complete chat server for web pages:

```cpp
#include <iostream>
#include "asock/asock_websocket_server.hpp"

int main() {
    asock::ASockWebSocketServer server;
    // called once for every complete message
    server.SetCbOnRecvedCompletePacket([&](asock::Context*, const char* data, size_t len) {
        return server.SendTextToAll(data, len) > 0; // to every open browser
    });
    if (!server.RunWebSocketServer("127.0.0.1", 9990)) {
        std::cerr << server.GetLastErrMsg() << "\n";
        return 1;
    }
    std::cin.get(); // Enter stops the server
}
```

In the browser, `new WebSocket("ws://127.0.0.1:9990")` is enough to join.

## Add it to your project

**Copy the headers.** Download the
[latest release](https://github.com/jeremyko/ASockLib/releases/latest) and copy its folder
`include/asock` into your project:

```
my_project/
    main.cpp
    third_party/
        asock/
```

Then compile. That is all:

```
g++ -std=c++11 main.cpp -I third_party -pthread    # Linux
clang++ -std=c++11 main.cpp -I third_party         # macOS
cl /EHsc main.cpp /I third_party                   # Windows (Visual Studio)
```

**Or let CMake download it:**

```cmake
include(FetchContent)
FetchContent_Declare(asock
    GIT_REPOSITORY https://github.com/jeremyko/ASockLib
    GIT_TAG        2.5.0
)
FetchContent_MakeAvailable(asock)

target_link_libraries(my_app PRIVATE asock::asock)
# only needed if your project does not set the C++ standard (macOS uses C++98 then)
target_compile_features(my_app PRIVATE cxx_std_11)
```

**Or use [vcpkg](https://github.com/microsoft/vcpkg):** `vcpkg install asock`

See [Getting started](docs/guide/getting-started.md) for the details, and
[Encryption](docs/guide/tls.md) for TLS.

## Why ASock?

What you no longer have to write:

| Without ASock | With ASock |
|---|---|
| buffer the received bytes until a message is complete | automatic TCP buffering: the callback gets [whole messages](docs/guide/raw-mode.md) |
| keep the data if `send()` fails with `EAGAIN` / `EWOULDBLOCK` (Linux, macOS) or `WSAEWOULDBLOCK` (Windows), and try again later | automatic too: ASock buffers the data and retries by itself, up to a [limit for each connection](docs/guide/sending.md) |
| an event loop for every system: epoll, kqueue, IOCP | start the server, that is all |
| use locks to send from other threads, and check if the client is still connected | [`SendDataById()`](docs/guide/sending.md): call it from any thread, it returns `false` if the client is gone |
| connect again after the connection was lost | [`SetAutoReconnect()`](docs/guide/connections.md) |
| a web server in between, so that web pages can reach your program | [`ASockWebSocketServer`](docs/guide/websocket-server.md): they connect directly |
| your own protocol to transfer files | [`SendFileById()`](docs/guide/files.md): files of any size |
| OpenSSL code for encrypted connections | [`ASockTlsServer`](docs/guide/tls.md): the same callbacks |

- **Learn it once.** TCP, TLS, UDP, Unix domain sockets and WebSocket use the same callbacks.
- **Talks to programs without ASock.** [Raw mode](docs/guide/raw-mode.md) sends only your bytes:
  HTTP, Redis, or your own protocol. The [WebSocket client](docs/guide/websocket-client.md)
  connects to any WebSocket server.
- **Tested.** More than 400 tests run on all three systems, on Linux and macOS also with the
  address and thread sanitizers.
- **Fast, too.** The speed is similar to
  [Asio](https://github.com/jeremyko/ASockLib/blob/master/bench/result/asock-asio-bench.md).

**Documentation: <https://jeremyko.github.io/ASockLib/>**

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
- Composition or Inheritance class usage.
- Using epoll (linux), kqueue (macOS) and winsock (windows).
- No additional dependencies required (except for TLS).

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

The [sample](https://github.com/jeremyko/ASockLib/blob/master/sample/readme.md) folder has complete programs for TCP, TLS, UDP, UDS, files and
streaming.

## Guide

| Page | Content |
|---|---|
| [Getting started](docs/guide/getting-started.md) | install asock and use it with CMake |
| [Host names and IP addresses](docs/guide/addresses.md) | IPv4 and IPv6, who can connect, who the client is |
| [Wire format and raw mode](docs/guide/raw-mode.md) | programs that do not use asock, other protocols |
| [WebSocket server](docs/guide/websocket-server.md) | web pages connect to your program |
| [WebSocket client](docs/guide/websocket-client.md) | your program connects to a WebSocket server |
| [Encryption (TLS)](docs/guide/tls.md) | certificates, building with OpenSSL |
| [Sending](docs/guide/sending.md) | later or from another thread, when the peer receives slowly |
| [Sending files](docs/guide/files.md) | send, accept or refuse files |
| [Connections](docs/guide/connections.md) | disconnect a client, connect again |
| [Performance](docs/guide/performance.md) | several CPU cores, send batching, benchmark |
| [Socket options](docs/guide/socket-options.md) | keep alive, `TCP_NODELAY`, size of the buffers |
| [Errors](docs/guide/errors.md) | why something failed, your own log |
| [API overview](docs/api.md) | all classes and callbacks |
| [Internals](docs/internals.md) | how asock works inside |

The functions are described in the headers, and on the site above.
`doxygen docs/Doxyfile` creates its pages in `out/docs/html` (Doxygen 1.9.8 or later).

## Benchmark

**Result: [ASock 2.5.0 and Asio 1.38.2](https://github.com/jeremyko/ASockLib/blob/master/bench/result/asock-asio-bench.md) on Linux and Windows.**

See [Performance](docs/guide/performance.md) to run it yourself.
