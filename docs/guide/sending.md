# Sending

## Sending later or from another thread (TCP, IPC server)

Within a callback, use `SendData(context_ptr, ...)` with the `Context*` you were given.

**Do not store that pointer to send data later, after the callback has returned.** After a
connection is closed, the server uses the same `Context` for a new client, so your data
could go to the wrong client.

To send later, store `connection_id` and use `SendDataById()`. The id is unique for every connection and is never used again:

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
The connection stays open, so you decide: try again in `OnSendReady()`, drop the packet, or
give up.

Usually you only have to check the return value:

```cpp
if (!server.SendDataById(id, data_ptr, len)) {
    // not sent : the client receives too slowly, or the connection is closed
}
```

Optional: change the limit, or react before it is reached.

```cpp
server.SetMaxPendingSendSize(4 * 1024 * 1024); // before RunTcpServer()

size_t waiting = 0;
if (server.GetPendingSendSizeById(id, &waiting) && waiting > 1024 * 1024) {
    // more than 1MB is waiting : for example, skip data that is not important
}
```

To send more than fits, for example a video or the result of a large query, send until a packet
is refused, and go on in `OnSendReady()`. The memory stays below the limit.

```cpp
// a client. A server needs the same for each of its clients.
void SendMore() { // call it once to start, chunk_ is the first chunk
    while (!chunk_.empty()) {
        if (!SendToServer(chunk_.data(), chunk_.size())) {
            return; // OnSendReady() sends the same chunk again
        }
        chunk_ = ReadNextChunk(); // your function, empty : that was all
    }
}
void OnSendReady(asock::Context*) override { SendMore(); }
```

The peer receives normal packets. Begin each one with a byte that tells if it is data or the end.
Complete programs: [server_tcp_stream.cpp](https://github.com/jeremyko/ASockLib/blob/master/sample/server_tcp_stream.cpp), [client_tcp_stream.cpp](https://github.com/jeremyko/ASockLib/blob/master/sample/client_tcp_stream.cpp).

- `OnSendReady()` (or `SetCbOnSendReady()`) is invoked once after a packet was refused, as soon
  as not more than half of the limit is waiting. If a large packet is refused although less was
  waiting, it is invoked when nothing is waiting any more. TCP, TLS and IPC only.
- Choose a lower limit if you have many clients: the limit applies to each of them.
- Clients use `client.SetMaxPendingSendSize()` and `client.GetPendingSendSize()`.
- The size is not only your data: ASock adds the memory that it needs to manage each
  waiting packet (up to a few hundred bytes). With many tiny packets, the limit is
  therefore reached long before your data alone is that large.
- If nothing is waiting, a packet is always accepted, even if it is larger than the limit.
- `0` means no limit: the memory grows as long as the peer does not receive.
- Never wait within a callback until the waiting data is sent, it may wait forever: the
  thread that runs your callback usually also has to send this data, and it can only do
  so after your callback has returned. Return from the callback, and check the size
  later, for example in your own thread.
