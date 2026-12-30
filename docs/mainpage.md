# ASock API

How to install and use asock, with examples: see `README.md` of the repository.
How it works inside: @ref internals.

| Transport | Server | Client | Header |
|---|---|---|---|
| TCP | asock::ASockTcpServer | asock::ASockTcpClient | `asock/asock_tcp_server.hpp`, `asock/asock_tcp_client.hpp` |
| TLS (needs OpenSSL) | asock::ASockTlsServer | asock::ASockTlsClient | `asock/asock_tls_server.hpp`, `asock/asock_tls_client.hpp` |
| WebSocket | asock::ASockWebSocketServer | asock::ASockWebSocketClient, or a browser | `asock/asock_websocket_server.hpp`, `asock/asock_websocket_client.hpp` |
| WebSocket with TLS (needs OpenSSL) | asock::ASockTlsWebSocketServer | asock::ASockTlsWebSocketClient, or a browser | `asock/asock_tls_websocket_server.hpp`, `asock/asock_tls_websocket_client.hpp` |
| UDP | asock::ASockUdpServer | asock::ASockUdpClient | `asock/asock_udp_server.hpp`, `asock/asock_udp_client.hpp` |
| IPC (unix domain socket) | asock::ASockIpcServer | asock::ASockIpcClient | `asock/asock_ipc_server.hpp`, `asock/asock_ipc_client.hpp` |

## Callbacks

Derive from a class and override the function, or keep the object as a member and set the
callback. If both are there, only the callback that was set is invoked.

| Override | Or set with | Invoked |
|---|---|---|
| `OnRecvedCompleteData()` | `SetCbOnRecvedCompletePacket()` | for every packet |
| `OnClientConnected()` | `SetCbOnClientConnected()` | server: new client |
| `OnClientDisconnected()` | `SetCbOnClientDisconnected()` | server: a connection was closed |
| `OnSendReady()` | `SetCbOnSendReady()` | a packet was refused because too much data was waiting, now there is room again |
| `OnFileOffered()` | `SetCbOnFileOffered()` | the peer wants to send a file : where to save it, or refuse it |
| `OnFileReceived()` | `SetCbOnFileReceived()` | a file that you accepted was saved, or it failed |
| `OnFileSent()` | `SetCbOnFileSent()` | the result of a file that you have sent |
| `OnConnectedToServer()` | `SetCbOnConnectedToServer()` | client: there is a new connection, the first one or a later one |
| `OnDisconnectedFromServer()` | `SetCbOnDisconnectedFromServer()` | client: the connection was lost |
| `OnWebSocketRequest()` | `SetCbOnWebSocketRequest()` | WebSocket server: a client wants to connect, accept or refuse it |
| `OnRecvedPong()` | `SetCbOnRecvedPong()` | WebSocket: the other side has answered a ping |
| `OnError()` | `SetCbOnError()` | an error that no function can return, see [Errors](#errors) |

They are invoked by the threads of asock, for different clients at the same time. See
asock::ASockServerBase::SetServerThreadCount().

## Addresses

Clients accept host names, IPv4 and IPv6 addresses. Servers accept IPv4 and IPv6 addresses,
`"::"` is for both. asock::ASockServerBase::GetClientAddress() tells who the client is.

## Connecting again

asock::ASockClientBase::SetAutoReconnect() : the client connects again by itself if the connection is
lost. `OnConnectedToServer()` is the place for a login.

## Socket options

asock::ASockOptionBase has the functions for keep alive, `TCP_NODELAY`, the size of the buffers and
all other options. asock::ASockServerBase::SetSocketOptionById() changes one connection of a server.

## Which function sends?

| Where | Function |
|---|---|
| server, within a callback of this client | `SendData()` |
| server, later or in another thread | `SendDataById()` |
| client | `SendToServer()` |
| server, a file | `SendFileById()` |
| client, a file | `SendFileToServer()` |
| WebSocket server | `SendText()`, `SendBinary()`, `SendTextById()`, `SendBinaryById()`, `SendTextToAll()`, `SendBinaryToAll()` |
| WebSocket client | `SendTextToServer()`, `SendBinaryToServer()` |

## Errors {#errors}

Functions return `false` and `GetLastErrMsg()` tells the reason. `OnError()` tells what happens in
the threads of asock, for example why a connection was closed, see asock::ErrorInfo. asock does not
throw its own exceptions, and it does not catch the ones of your callbacks.

@namespace asock
Everything of the library is in this namespace.
