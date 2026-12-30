# Connections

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
- If the network is interrupted, nobody tells the client. [`SetKeepAlive()`](socket-options.md) finds
  out.
- Without inheritance, use `SetCbOnConnectedToServer()` and `SetCbOnDisconnectedFromServer()`.
