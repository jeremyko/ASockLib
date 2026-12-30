# ASockLib

**A portable C++11 header-only library for exchanging messages and files over TCP, UDP and Unix domain sockets.**

You send a message, and the callback of the other side gets the whole message. ASock does the
rest: splitting the byte stream into messages, waiting when the peer is slow, and sending from
any thread. The same code works on Linux, macOS and Windows, and they can talk to each other.

To communicate with a program that uses another library, see
[Wire format](docs/guide/raw-mode.md). For protocols like HTTP, see
[Raw mode](docs/guide/raw-mode.md). For web pages, see
[WebSocket server](docs/guide/websocket-server.md). To connect to a WebSocket server, see
[WebSocket client](docs/guide/websocket-client.md).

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
- It performs buffering internally(TCP,UDS).
- When all user data is received, the user-specified callback is called.
- No repeat send calls until all are sent. When send returns
WSAEWOULDBLOCK / EWOULDBLOCK / EAGAIN, It will be added to the queue and sent later.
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

## Install

This is a header-only library, so you can just add the folder `include/asock` to your project, or
use [vcpkg](https://github.com/microsoft/vcpkg):

```
vcpkg install asock
```

See [Getting started](docs/guide/getting-started.md) for CMake, with FetchContent or installed.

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

**Result: [ASock 2.4.0 and Asio 1.38.2](https://github.com/jeremyko/ASockLib/blob/master/bench/result/asock-2.4.0-asio-1.38.2.md) on Linux and Windows.**

See [Performance](docs/guide/performance.md) to run it yourself.
