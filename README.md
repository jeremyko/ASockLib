# ASockLib

## Features

**A C++11 header-only, simple and easy cross-platform socket library.**

- Supports TCP, UDP and Unix Domain Socket(UDS).
- It performs buffering internally(TCP,UDS).
- When all user data is received, the user-specified callback is called.
- No repeat send calls until all are sent. When send returns
WSAEWOULDBLOCK / EWOULDBLOCK / EAGAIN, It will be added to the queue and sent later.
- Composition or Inheritance class usage.
- Using epoll (linux), kqueue (macOS) and winsock (windows).
- No additional dependencies required.

## Upgrading from 2.x to 3.0.0 (Linux, TCP and IPC server)

**The callbacks of different clients now run at the same time**, because the server uses all
CPU cores. Before, it used 1 thread and the callbacks ran one after another. If your
callbacks share data without protecting it, the data is damaged or the program crashes,
and the compiler does not warn you. Do one of these:

- Protect the shared data, see [Using several CPU cores](#using-several-cpu-cores-tcp-ipc-server).
- Or keep the former behavior with one line, before running the server:

  ```cpp
  server.SetServerThreadCount(1);
  ```

Nothing changes on Windows and macOS: do not add this line there. (On Windows, the server
already used all CPU cores. With this line it would use fewer threads than before.)
The wire format is the same as in 2.x.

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
      GIT_TAG        229c574a24a13a1c53e24d2533a7a2ef1874bf65 #2.1.0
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
  The sample code has no dependencies, but is not required for asock installation.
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

## Wire format

Every packet (TCP, UDP, IPC) is a 4 byte header followed by your data. The header is the
length of your data as an unsigned integer, most significant byte first (big endian).
It is the same on all platforms.

```
"hello"  ->  00 00 00 05  68 65 6c 6c 6f
```

**This is not compatible with former versions**, which sent the length as 10 bytes of text.
Update servers and clients together. If only one side is updated, the receiver refuses the
data and closes the connection (UDP: the packet is dropped).

## Using several CPU cores (TCP, IPC server)

The server uses as many threads as the PC has CPU cores. You do not have to do anything
for that. To choose the number yourself, call `SetServerThreadCount()` before running the
server:

```cpp
asock::ASockTcpServer server;
server.SetServerThreadCount(4);
server.RunTcpServer("127.0.0.1", 9990);
```

| | Linux | Windows | macOS |
|---|---|---|---|
| not called, or `SetServerThreadCount()` | number of CPU cores | number of CPU cores | 1 |
| `SetServerThreadCount(4)` | 4 | 4 | 1 |
| `SetServerThreadCount(1)` | 1 | 1 | 1 |

**With more than 1 thread, the callbacks of different clients run at the same time.**
Protect the data that they share, otherwise it is damaged or the program crashes:

```cpp
std::atomic<int> total{0};          // not : int total = 0;

std::mutex users_lock;
std::map<uint64_t, User> users;     // every access : std::lock_guard<std::mutex> lock(users_lock);
```

- On Linux, `SetServerThreadCount(1)` makes all callbacks run one after another. Then this
  protection is not necessary, unless your own threads use the data too.
- On Windows, this protection is always necessary, even with 1 thread: another thread
  accepts the clients and calls `OnClientConnected()`.
- The receive callbacks of one client never run at the same time, and its packets stay in
  order.
- On Linux, a client is handled by the same thread until it disconnects. If a callback
  takes long, the other clients of that thread wait, but not the clients of other threads.
- If your callbacks wait for something (a database, for example), more threads than CPU
  cores can help. Measure your own case with [bench](bench/README.md).
- On Linux, only the cores that the process may use are counted (`taskset`,
  `docker run --cpuset-cpus`). But a limit of the CPU time (`docker run --cpus=2`) is not
  noticed: the number is that of the whole PC. Choose it yourself: `SetServerThreadCount(2)`.
- It has no effect on UDP servers: the callbacks run one after another.
- It returns `false` if the server is already running, or if the number is 0.

## Sending later or from another thread (TCP, IPC server)

Within a callback, use `SendData(context_ptr, ...)` with the `Context*` you were given.
**Do not keep that pointer.** After a connection is closed, the server uses the same
`Context` for a new client, and data meant for the old client would go to the new one.

Keep `connection_id` instead. It is unique for every connection and is never used again:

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
The connection stays open, so you decide: try again later, drop the packet, or give up.

```cpp
server.SetMaxPendingSendSize(4 * 1024 * 1024); // before RunTcpServer()

size_t waiting = 0;
if (!server.GetPendingSendSizeById(id, &waiting)) {
    // the connection is closed
} else if (waiting > 1024 * 1024) {
    // the client is slow : send less
}
```

- Choose a lower limit if you have many clients: the limit applies to each of them.
- Clients use `client.SetMaxPendingSendSize()` and `client.GetPendingSendSize()`.
- The size is the memory in use, so every waiting packet counts a little more than its
  data (up to a few hundred bytes).
- If nothing is waiting, a packet is always accepted, even if it is larger than the limit.
- `0` means no limit: the memory grows as long as the peer does not receive.
- Do not wait within a callback until everything is sent. On Linux and macOS, the
  same thread sends the waiting data. On Windows, this applies if
  `SetServerThreadCount()` leaves no other thread free.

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
  disconnect after it received the message.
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

- Your callback sends a packet and then waits, before returning, for the peer to react
  to it. The packet is not sent until the callback returns, so both sides would wait
  forever (deadlock).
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
2.8x (Linux) and 6.8x (Windows) faster. Measure your own case with [bench](bench/README.md).

## Benchmark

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

## Sample code
The following is a tcp echo example using class inheritance. See the sample folder for all examples. 
You can find composition usage and udp, domain socket example too.

### tcp echo server

```cpp
//This is an inheritance usage.  
#include "asock/asock_tcp_server.hpp"

class Server : public asock::ASockTcpServer {
  private:
    bool OnRecvedCompleteData(asock::Context* context_ptr,
                              const char* const data_ptr, size_t len) override {
        //user specific : - your whole data has arrived.
        std::cout << "recved [" << std::string(data_ptr, len) << "]\n";
        if(! SendData(context_ptr, data_ptr, len) ) {
            std::cerr << GetLastErrMsg() <<"\n"; 
            return false;
        }
        return true;
    }
    void OnClientConnected(asock::Context* context_ptr) override {
        std::cout << "client connected : socket fd ["<< context_ptr->socket <<"]\n";
    }
    void OnClientDisconnected(asock::Context* context_ptr) override {
        std::cout << "client disconnected : socket fd ["<< context_ptr->socket <<"]\n";
    }
};

int main(int argc, char* argv[]) {
    Server Server; 
    if(!Server.RunTcpServer("127.0.0.1", 9990 )) {
        std::cerr << Server.GetLastErrMsg() <<"\n"; 
        exit(EXIT_FAILURE);
    }
    std::cout << "server started" << "\n";
    while( Server.IsServerRunning() ) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    std::cout << "server exit...\n";
    exit(EXIT_SUCCESS);
}

```

#### tcp echo client

```cpp
//This is an inheritance usage.  
#include "asock/asock_tcp_client.hpp"

class Client : public asock::ASockTcpClient {
  private:
    bool OnRecvedCompleteData(asock::Context* ,
                              const char* const data_ptr, size_t len) override {
        //user specific : - your whole data has arrived.
        std::cout << "server response [" << std::string(data_ptr, len) << "]\n";
        return true;
    }
    void OnDisconnectedFromServer() override {
        std::cout << "server disconnected, terminate client\n";
        Disconnect();
    }
};

int main(int argc, char* argv[]) {
    Client client;
    if(!client.InitTcpClient("127.0.0.1", 9990 ) ) {
        std::cerr << client.GetLastErrMsg() <<"\n"; 
        exit(EXIT_FAILURE);
    }
    std::string user_msg;
    while( getline(std::cin, user_msg) && client.IsConnected() ) {
        if(user_msg.empty()) {
            continue;
        }
        if(! client.SendToServer(user_msg.c_str(), user_msg.length()) ) {
            std::cerr << client.GetLastErrMsg() <<"\n"; 
            exit(EXIT_FAILURE);
        }
    } //while
    exit(EXIT_SUCCESS);
}
```
