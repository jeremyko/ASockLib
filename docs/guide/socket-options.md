# Socket options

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
