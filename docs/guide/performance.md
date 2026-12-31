# Performance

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
12.4x (Linux) and 5.8x (Windows) faster. Measure your own case with [bench](https://github.com/jeremyko/ASockLib/blob/master/bench/README.md).

## Benchmark

**Result: [ASock 2.5.0 and Asio 1.38.2](https://github.com/jeremyko/ASockLib/blob/master/bench/result/asock-asio-bench.md) on Linux and Windows.**

The [bench](https://github.com/jeremyko/ASockLib/blob/master/bench/README.md) folder compares ASock with [Asio](https://think-async.com/Asio/)
using TCP and UDP echo servers. It is not built by default, and it is not required to use asock.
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
See [bench/README.md](https://github.com/jeremyko/ASockLib/blob/master/bench/README.md) for the options and how to read the result.
