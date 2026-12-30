# ASock samples

Every sample is a pair: start the server first, then the client. Three samples communicate with
programs that do not use asock: [HTTP](#http-sample-server_tcp_http),
[Redis](#redis-sample-client_tcp_redis) and [WebSocket](#websocket-sample-server_websocket_inh).

| Transport | Server | Client | Usage | Address |
|---|---|---|---|---|
| TCP | `server_tcp_inh.cpp` | `client_tcp_inh.cpp` | inheritance | 127.0.0.1:9990 |
| TCP | `server_tcp_comp.cpp` | `client_tcp_comp.cpp` | composition | 127.0.0.1:9990 |
| TCP | `server_tcp_eo.cpp` | `client_tcp_eo.cpp` | composition | 127.0.0.1:9990 |
| TCP | `server_tcp_file.cpp` | `client_tcp_file.cpp` | inheritance | 127.0.0.1:9990 |
| TCP | `server_tcp_stream.cpp` | `client_tcp_stream.cpp` | inheritance | 127.0.0.1:9990 |
| TCP | `server_tcp_http.cpp` | a browser or curl | inheritance | 127.0.0.1:9990 |
| TCP | a Redis server | `client_tcp_redis.cpp` | inheritance | 127.0.0.1:6379 |
| WebSocket | `server_websocket_inh.cpp` | `client_websocket_inh.cpp`, or `client_websocket.html` in a browser | inheritance | 127.0.0.1:9990 |
| TLS | `server_tls_inh.cpp` | `client_tls_inh.cpp` | inheritance | 127.0.0.1:9990 |
| UDP | `server_udp_inh.cpp` | `client_udp_inh.cpp` | inheritance | 127.0.0.1:9990 |
| UDP | `server_udp_comp.cpp` | `client_udp_comp.cpp` | composition | 127.0.0.1:9990 |
| IPC (Unix domain socket) | `server_ipc_inh.cpp` | `client_ipc_inh.cpp` | inheritance | path of the socket file |
| IPC (Unix domain socket) | `server_ipc_comp.cpp` | `client_ipc_comp.cpp` | composition | path of the socket file |

The part of the file name after the transport tells how the library is used:

| Name | Meaning |
|---|---|
| `xxx_inh.cpp` | inheritance usage: derive from the asock class and override `OnRecvedCompleteData()` etc. |
| `xxx_comp.cpp` | composition usage: the asock class is a member, the callbacks are set with `SetCbOnRecvedCompletePacket()` etc. |
| `xxx_eo.cpp` | "each other": the server and the client randomly exchange data with each other |
| `xxx_file.cpp` | the client sends files to the server |
| `xxx_stream.cpp` | the server sends more data than it wants to keep in memory |
| `xxx_http.cpp`, `xxx_redis.cpp` | raw mode: another protocol instead of the asock header |

## Build

The samples are built by default. TLS needs OpenSSL, and is built only with
`-DJEREMYKO_ASOCK_TLS=ON`. Run these commands in the root folder of the repository:

```
cmake -S . -B out -DCMAKE_BUILD_TYPE=Release
cmake --build out --config Release
```

## Echo samples (`inh`, `comp`)

The client sends each line that you type, the server sends it back, and the client prints it.
Press Ctrl+C to stop.

| Sample | Server | Client |
|---|---|---|
| TCP | `server_tcp_inh` | `client_tcp_inh` |
| TLS | `server_tls_inh cert.pem key.pem` | `client_tls_inh ca.pem localhost` |
| UDP | `server_udp_inh` | `client_udp_inh` |
| IPC | `server_ipc_inh /tmp/asock.sock` | `client_ipc_inh /tmp/asock.sock` |

The `comp` samples have the same arguments.

### Certificates for the TLS sample

```
openssl req -x509 -newkey rsa:2048 -nodes -days 365 -keyout ca-key.pem -out ca.pem -subj "/CN=my test ca"

openssl req -x509 -newkey rsa:2048 -nodes -days 365 -keyout key.pem -out cert.pem -CA ca.pem -CAkey ca-key.pem -subj "/CN=localhost" -addext "subjectAltName=DNS:localhost" -addext "basicConstraints=critical,CA:FALSE"
```

## Exchange sample (`server_tcp_eo`, `client_tcp_eo`)

An example in which the server and the client randomly exchange data with each other. Both
sides send from several threads at the same time. No input is necessary: the client checks
all answers, prints the counts and the elapsed time, and exits.

| Sender | Messages |
|---|---|
| client | 200 connections x 10 threads x 10 messages, the server echoes each one |
| server | 10 threads x 10 messages for each connection, sent with `SendDataById()` |

The server sends from its own threads, so it keeps the `connection_id` and not the
`Context*`, which must not be used outside of the callbacks.

## File sample (`server_tcp_file`, `client_tcp_file`)

The server saves the files in the folder `received`, which must exist. The client sends the
files, prints the results and exits.

```
server_tcp_file received
client_tcp_file a.zip b.jpg
```

The server refuses files that are larger than 1 GB. A file with the same name is replaced.

## Stream sample (`server_tcp_stream`, `client_tcp_stream`)

The server sends 200 MB to every client, and the client receives them slowly on purpose. At the
end, the client compares the checksum and exits. Start several clients to see that each one gets
its own stream.

```
client 1 : sent  20 MB, paused 7 times, at most 1.0 MB waited in memory
client 1 : sent  40 MB, paused 17 times, at most 1.0 MB waited in memory
```

- **Sending:** the server sends until `SendData()` refuses a packet, because 1 MB is waiting
  (`SetMaxPendingSendSize()`). `OnSendReady()` goes on with the same packet.
- **Receiving:** the first byte of every packet tells what it is, `D` for data and `E` for the
  end. The client uses each piece immediately.

To send your own data, replace `MakeNextPacket()`.

## HTTP sample (`server_tcp_http`)

A small HTTP server that uses `SetRawMode(true)`. Open http://127.0.0.1:9990 in a browser, or:

```
curl http://127.0.0.1:9990 http://127.0.0.1:9990
curl -d "hello" http://127.0.0.1:9990/echo
```

`OnRecvedRawData()` returns 0 until the request is complete, then the length of the request.
`Context::user_data` counts the requests of each connection. After the last answer,
`DisconnectAfterSendById()` closes the connection. It is not a complete web server: for example,
it refuses requests with `Transfer-Encoding: chunked`.

## Redis sample (`client_tcp_redis`)

Sends each line that you type as a command to a Redis server, and prints the reply. The address
and the port are optional.

```
client_tcp_redis 127.0.0.1 6379
SET name asock
GET name
```

The words are separated by spaces, quotation marks have no meaning.

## WebSocket sample (`server_websocket_inh`)

A small chat. Start the server, then open the file `client_websocket.html` in two browser windows.
What you type in one of them appears in both.

`SendTextToAll()` sends each message to every client. `OnWebSocketRequest()` reads the name from the
path, keeps it in `Context::user_data`, and refuses web pages that are not from this computer.

`client_websocket_inh` takes part in the same chat without a browser. If you restart the server, it
connects again. It can also connect to another server:

```
client_websocket_inh ws://example.com/path
```
