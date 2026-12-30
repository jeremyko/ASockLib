# Errors

If a function returns `false`, `GetLastErrMsg()` tells the reason. Everything else happens later,
in the threads of ASock, where no function can return it. `OnError()` tells you about that, for
example why the server has closed a connection. Use it to write the errors to your own log:

```cpp
server.SetCbOnError([](const asock::ErrorInfo& error) {
    if (error.level == asock::EnumErrorLevel::LEVEL_ERROR) {
        std::cerr << "error: " << error.msg << "\n";
    } else {
        std::cerr << "warning: " << error.client_address << " " << error.msg << "\n";
    }
});
```

```
warning: 192.168.0.5:50012 invalid packet header received
warning: 192.168.0.7:41822 tls handshake error [error:0A00009C:SSL routines::http request]
error: accept error [Too many open files]
```

- **`LEVEL_ERROR` concerns the whole server or client**, for example a server that had to stop, or
  one of your callbacks is not used correctly.
- **`LEVEL_WARNING` concerns one client, one packet or one file**, or one try to connect again.
  This is normal on the internet: everybody can send invalid data to a server.
- If a function returns `false`, `OnError()` is not called for that error, so you do not get it
  twice. A problem that goes on, such as too many open files, is reported only once.
- It is not an error if the peer closes the connection. Then only `OnClientDisconnected()` or
  `OnDisconnectedFromServer()` is called. If there was an error, `OnError()` is called before them.
- `error.connection_id` is the id of the client. It is `0` if there is no client, or if your
  callbacks do not know it yet, for example because its TLS handshake failed.
  `error.client_address` tells you who it was in that case too.
- `error.where` is the place in the source code of ASock. Please add it if you report a bug.
- Several threads may call `OnError()` at the same time, and you should not wait in it. You may
  call the functions of the server or the client there.
- Without a callback, only `LEVEL_ERROR` is printed, to `stderr`.
- With inheritance, override `OnError()`. Servers and clients have the same function.
