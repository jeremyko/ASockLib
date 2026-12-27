# ASock samples

Every sample is a pair: start the server first, then the client.

| Transport | Server | Client | Usage | Address |
|---|---|---|---|---|
| TCP | `server_tcp_inh.cpp` | `client_tcp_inh.cpp` | inheritance | 127.0.0.1:9990 |
| TCP | `server_tcp_comp.cpp` | `client_tcp_comp.cpp` | composition | 127.0.0.1:9990 |
| TCP | `server_tcp_eo.cpp` | `client_tcp_eo.cpp` | composition | 127.0.0.1:9990 |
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

## Build

The samples are built by default. TLS needs OpenSSL, and is built only with
`-DJEREMYKO_ASOCK_TLS=ON`. Run these commands in the root folder of the repository:

```
cmake -S . -B out -DCMAKE_BUILD_TYPE=Release
cmake --build out --config Release
```

## Echo samples (all except `eo`)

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
