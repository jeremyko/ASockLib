# Internals {#internals}

For those who change asock itself. Users of the library do not need this.

## Files

| File in `include/asock` | Content |
|---|---|
| `asock_*_server.hpp`, `asock_*_client.hpp` | the public classes: check the arguments, choose the transport |
| `internal/asock_comm.hpp` | `Context`, packet header, `PacketFormat`, `ConnectionTable`, `TlsHandshakeTable`, `TlsSession`, log macros |
| `internal/asock_buffer.hpp` | `CumBuffer`, the circular receive buffer |
| `internal/asock_address.hpp` | `ResolveHost()`, `AddressConnector`, address texts: host names, IPv4 and IPv6 for all platforms |
| `internal/asock_socket_option.hpp` | `SocketOption`, and `ASockOptionBase`: the functions for socket options for all platforms |
| `internal/asock_error.hpp` | `ErrorInfo`, `LastErrMsg`, `ErrMsgRecorder`, and `ASockErrorBase`: error messages for all platforms |
| `internal/asock_reconnect.hpp` | `ReconnectWait`: how long a client waits before it connects again |
| `internal/asock_nix_*.hpp` | Linux (epoll) and macOS (kqueue) |
| `internal/asock_win_*.hpp` | Windows: servers use IOCP, clients use `WSAPoll` |
| `internal/asock_tls_openssl.hpp` | `TlsSession` made with OpenSSL. Only the TLS classes include it. |
| `internal/asock_websocket.hpp` | `WebSocketReader`, `WebSocketRequest`, and `ASockWebSocketServerBase`: the WebSocket server for all platforms |
| `internal/asock_websocket_client.hpp` | `WebSocketUrl`, `WebSocketResponse`, and `ASockWebSocketClientBase`: the WebSocket client for all platforms |
| `internal/asock_file.hpp` | the frames of a file, `FileReader`, `FileWriter`, and `ASockFileBase`: file transfer for all platforms |

`ASockServerBase` and `ASockClientBase` exist twice, for nix and for windows, with the same
public functions. Change both, and keep their comments equal. The `asock_win_*` files must
have CRLF line endings.

## Threads

| | Threads |
|---|---|
| Server, Linux and macOS | `SetServerThreadCount()` threads, each with its own epoll/kqueue (`ServerLoop`). Every thread accepts, and the clients are distributed evenly. A client stays with one thread. |
| Server, Windows | one accept thread and the worker threads of one completion port. Only one receive per connection is outstanding, so its packets are handled in order, by any worker. |
| UDP server | one thread, it handles one datagram after another |
| Client | one thread |

User callbacks run in these threads. asock never holds a `ctx_lock` while it invokes one.
On windows, several workers may handle one connection at the same time: one is receiving,
others have completed a send. `LockCallback()` makes them invoke its callbacks one after
another. With `SetServerThreadCount(1)`, this applies to all connections of the server.

## Locks

`Context::ctx_lock` protects the socket, the waiting data, the send batch and the TLS session
of one connection. It is held during the system call that sends.

Take the locks in this order, never the other way round:

1. windows server: the lock of `LockCallback()`
2. the lock inside `ConnectionTable` or `TlsHandshakeTable`
3. `ctx_lock`

So never call a function of these tables, or invoke a callback, while holding a `ctx_lock`.

## Lifetime of a Context

A server uses a `Context` again for a new client. Its address therefore does not identify a
connection. `connection_id` does: it is unique in the process, and `ConnectionTable` finds
the `Context` of a living connection and locks it.

On windows, the system uses the memory of a `Context` until every outstanding operation has
completed. `recv_ref_cnt` and `send_ref_cnt` count them, and the `Context` is reused only when
both are 0. `StopServer()` closes the sockets and waits for that. Within a callback, it can not
wait and only sets `is_stopping_`: then the worker threads close a connection instead of handling
it.

## Addresses and connecting

`SocketAddress` is an IPv4 or IPv6 address. `ParseIp()` reads one without asking a DNS server,
servers use only this.

`OpenSocket()` of a client calls `ResolveHost()`. `getaddrinfo()` cannot be interrupted, so names
are looked up in a detached thread that uses nothing of the client: after the timeout, the
client goes on and the thread ends alone. `AddressConnector` then connects to the first address,
and to the next one if nothing has happened for 250 ms or if one has failed, without giving up
the others. This matters on Windows: `localhost` is `::1` first, and a refused connection is
reported only after 2 seconds.

`Disconnect()` can be called while a client is connecting. It sets `is_stop_requested_`, and
everything that waits (looking up a name, connecting, the handshake of TLS) checks this every 10 ms.

A server socket with an IPv6 address always gets `IPV6_V6ONLY = 0`. The default is 1 on windows
and 0 on Linux and macOS. Its IPv4 clients have IPv4-mapped IPv6 addresses (RFC 4291),
`GetAddressText()` removes the prefix of these.

`Context::client_addr` is set when a client is accepted, and by every datagram that is received.
It is not cleared when the connection ends: the disconnected callback may still ask for it.
`udp_remote_addr` is the same memory, for programs that were written before.

## Life of a client

`ConnectToServer()` runs in the thread of the user. It calls `TryConnect()`, which connects and ends
with `StartConnection()`: from then on, `is_connected_` is true. Then it starts the client thread and
waits until `OnConnectedToServer()` has returned.

The client thread invokes `OnConnectedToServer()` and handles the events in `HandleConnection()`. If
the connection is lost, it ends. With `SetAutoReconnect()`, `Reconnect()` waits and calls
`TryConnect()` again and again in the same thread. So one thread does everything for a client, and
`TryConnect()` must not assume that it runs in the thread of the user.

- **Sending during `OnConnectedToServer()`:** `is_connected_callback_running_` is set together with
  `is_connected_`, both with the `ctx_lock`. `IsUsable()` then only allows the client thread to send.
- **`Disconnect()` at the same moment:** it sets `is_stop_requested_` first and then resets
  `is_connected_`. `StartConnection()` does it the other way round: it sets `is_connected_` and then
  checks `is_stop_requested_`. So one of them always notices the other one.
- **`disconnect_lock_`** is held while the thread of the user is connecting, so `Disconnect()` of
  another thread does not close a socket that is still being used.
- **Socket options** that are set while the client is connecting are applied by `StartConnection()`,
  see `is_option_changed_`.

## Socket options

`ASockOptionBase` keeps the options of the user in `socket_options_`, and `ApplySocketOptions()` sets
them on every new socket: after the options of asock itself, so the user has the last word, and
before `bind()` or `connect()`, because some of them have no effect later.

A server sets them only on the listening socket. The accepted sockets take them over from there, so
this costs nothing for each connection. The exceptions are IPC on Linux, and everything on macOS,
where the idle time of keep alive is not taken over: there they are set on every accepted socket.

## Errors

Every error goes to one place. If the function that fails was called by the user, it sets `err_msg_`
and returns `false`. If it was called by a thread of asock, that thread must report it:

- **Not about a connection, or the connection goes on:** `ReportError()` or `ReportWarning()`. They
  invoke the callback of the user, so do not hold a `ctx_lock` or the lock of a table.
- **The connection must be closed:** `SetCloseReason()` where the error is found, also with the
  `ctx_lock`. It keeps the reason in the `Context`, and only the first one counts. The thread that
  closes the connection calls `ReportCloseReason()` before the disconnected callback. If there is no
  reason, nothing is reported: the peer has closed the connection, or the user.
- **The reason was set by a function that was called:** do not read `err_msg_`, another thread may
  have replaced it already. `ErrMsgRecorder` gets the messages of its own thread.

Sending and receiving also fail if the peer has just closed the connection. `IsClosedByPeer()` knows
these error codes, they are not a reason.

## Receiving

1. The data is received into the `CumBuffer` of the connection.
2. `OnCalculateDataLen()` reads the 4 byte header. A length above `SetMaxPacketLen()` closes
   the connection, before any memory is allocated. A too small buffer is enlarged.
3. The callback gets every complete packet, directly from the receive buffer. Only
   with TLS, a packet can wrap around the end of the buffer : it is copied first.
4. The rest stays in the buffer until more data arrives. `MoveToFront()` moves it to the front
   if the packet would not fit before the end of the buffer.

UDP: every datagram is a complete packet. The callback gets it directly from the receive buffer,
and the next one is received to the same place. On Linux and macOS, the server receives until
nothing is left (at most `MAX_RECV_DATAGRAMS`) before it waits for the next event.

With `SetRawMode(true)`, `HandleRecvedRawData()` replaces steps 2 to 4. The callback gets
everything that is in the buffer, and returns how much of it was used. After that, the rest is
always at the front of the buffer, and there is free space behind it: the buffer is enlarged if
necessary, up to `SetMaxPacketLen()`. So the code that receives is the same in both modes, and
the data never wraps around the end of the buffer.

`SetPacketDelimiter()` and `SetPacketLengthField()` turn the raw mode on and fill `PacketFormat`.
Then `HandleRecvedRawData()` calls `PacketFormat::GetPacketLen()` instead of the raw callback, and
gives complete packets to the usual one. `Context::searched_len` keeps how much was searched for
the delimiter, so a long packet that arrives in many pieces is searched only once.

## Sending

1. `IsPendingSendFull()` refuses the packet if too much data is waiting.
2. With `SetSendBatching(true)`, packets sent within the receive callback are collected.
   `SendBatchScope` sends them when all received packets are handled.
3. Otherwise header and data are sent immediately, without copying them.
4. What the system does not take is copied and sent later: by the thread that handles the
   connection (Linux, macOS, all clients), or by an overlapped send (windows server).

As soon as data waits, later packets wait behind it, so the order never changes.

With `SetRawMode(true)`, `GetHeaderLen()` is 0. That is the only difference.

If `IsPendingSendFull()` refuses a packet, it notes that in the `Context`. The thread that has
sent waiting data then calls `NotifySendReady()`, which invokes `OnSendReady()` once if there
is enough room.

## WebSocket

`ASockWebSocketServerBase` derives from `ASockTcpServer` or `ASockTlsServer`, and handles the
protocol in `OnRecvedRawData()`. The base classes know nothing about it, except for this:

- **Handshake:** if `is_websocket_` is set, a new client has `Context::is_ws_handshaking`. It stays
  in `TlsHandshakeTable` as if the handshake of TLS was not completed, and the user does not know
  it. `CompleteWebSocketHandshake()` then gives it a `connection_id` and invokes
  `OnClientConnected()`. With TLS, both handshakes follow each other, each with its own time limit.
- **Receiving:** `WebSocketReader` takes the bytes out of the receive buffer as they arrive, and
  removes the mask. It keeps an unfinished message in its own memory, not in the receive buffer. A
  length is checked before memory is allocated. `GiveCompleteData()` gives messages to the user.
- **Sending:** a frame is header and data in one piece. `SendDataToAll()` gets the ids first,
  and then sends to one client after the other, so it holds no lock of all clients.
- **Closing:** `SendLastData()` sends the close frame and does the same as
  `DisconnectAfterSendById()`, under one `ctx_lock`. So nothing can be sent behind a close frame.
  The server closes its direction first, as RFC 6455 demands.

`WebSocketReader` and `WebSocketRequest` need no socket, `websocket_test.cpp` tests them directly.

`ASockWebSocketClientBase` derives from `ASockTcpClient` or `ASockTlsClient` in the same way, and
uses the same `WebSocketReader`, which then refuses frames with a mask.

- **Handshake:** the client thread does it in `PerformWebSocketHandshake()`, before it invokes
  `OnConnectedToServer()`. It belongs to connecting: it has the same time limit, and if it fails,
  the function for connecting returns `false`, or `SetAutoReconnect()` tries again later.
- **Sending:** every frame has its own mask, which nobody can predict. `frame_lock_` makes sure that
  nothing is sent behind a close frame. It is taken before `ctx_lock`.
- **Time:** the client thread calls `CheckWebSocketTime()` regularly. It sends the pings of
  `SetAutoPing()`, and closes the connection if the server does not do it after a close frame.
- **`Disconnect()`** sends a close frame if that is possible without waiting: `EndWebSocket()`.

## Closing after sending

`DisconnectAfterSendById()` only sets `is_disconnect_after_send`. From then on, nothing more is
accepted from the user, and received data is thrown away. It must still be received: if a socket
with unread data is closed, the system may drop data that the peer did not get yet.

When nothing is waiting any more, `CloseIfAllSent()` closes the direction of sending. The
connection ends as usual when the peer closes it too. `closing_clients_` (a `TlsHandshakeTable`)
disconnects peers that do not do that in time.

## Files

A file is sent as frames between the packets. The highest bit of the header marks them, see
`EnumFileFrame`. Former versions close the connection, because the length is too large for them.

- **Sending:** `SendFilePieces()` reads and sends the next pieces, without holding `ctx_lock`
  while it reads. It is called by the thread that handles the connection as long as the socket
  is writable. The windows server has no such event: it posts `IO_FILE` to its own completion
  port. If more than one piece is waiting, or a packet of the user was refused, it stops until
  the waiting data was sent. So a file never needs much memory, and packets go first.
- **Receiving:** `HandleFileFrame()` writes the pieces to a temporary file, which gets its real
  name when it is complete. The receiver answers every `FRAME_BEGIN` with one `FRAME_RESULT`, in
  the same order. It does not wait for the end of a file that it refuses or can not save. The
  sender goes on without waiting for the answer, and stops when it arrives.
- **End of the connection:** `FailFiles()` reports all unfinished files before the disconnected
  callback.

## TLS

OpenSSL never touches the socket. It reads and writes memory (`BIO_s_mem`), and asock receives
and sends the encrypted data in the same way as unencrypted data.

- **Receiving:** encrypted data goes to `HandleEncryptedData()`, which decrypts it into the
  `CumBuffer`. From there on, everything is as without TLS. It decrypts until OpenSSL needs
  more: the system does not report data that is already inside OpenSSL.
- **Sending:** the check of the limit comes before the encryption. Encrypted data must not be
  dropped, the peer could not decrypt what follows. If sending it fails, the connection is
  closed.
- **Server handshake:** the client is in `TlsHandshakeTable`, and the user does not know it.
  After the handshake, it gets its `connection_id` and `OnClientConnected()` is invoked.
  Clients that take too long are disconnected.
- **Client handshake:** done by `TryConnect()`, before the user knows the connection. The first
  time, this is the thread that called `InitTlsClient()`, later it is the client thread.

`InitTls()`, `CreateTlsSession()` and `OnTlsHandshakeCompleted()` are the only connection
between the base classes and TLS. Without TLS, `Context::tls` is null.
