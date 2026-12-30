# Wire format and raw mode

## Wire format

ASock adds a 4 byte header in front of your data when it sends a packet (TCP, UDP, IPC), and
removes it when it receives one. The header is the length of your data as an unsigned integer,
most significant byte first (big endian). It is the same on all platforms.

```
"hello"  ->  00 00 00 05  68 65 6c 6c 6f
```

A program that uses another library must send this header too, and expect it when it receives.
If it can not do that, use the raw mode.

## Raw mode (TCP, TLS, IPC)

`SetRawMode(true)` turns the header off: ASock sends exactly your bytes, and gives you the
received bytes as they are. Use it to communicate with programs that do not know ASock, for
example to write an HTTP server or a Redis client. It is off by default.

A message can arrive in several pieces, or together with the next one. You decide where a
message ends, and return how many bytes you have used:

```cpp
class LineServer : public asock::ASockTcpServer {
  public:
    LineServer() { SetRawMode(true); } // before running the server
  private:
    // in this protocol, every message ends with a newline
    size_t OnRecvedRawData(asock::Context* context_ptr,
                           const char* const data_ptr, size_t len) override {
        const void* end = std::memchr(data_ptr, '\n', len);
        if (end == nullptr) {
            return 0; // not complete : called again when more data has arrived
        }
        const size_t line_len = static_cast<const char*>(end) - data_ptr + 1;
        SendData(context_ptr, data_ptr, line_len); // send it back
        return line_len; // called again at once if more data is left
    }
};
```

Complete programs: [server_tcp_http.cpp](https://github.com/jeremyko/ASockLib/blob/master/sample/server_tcp_http.cpp), [client_tcp_redis.cpp](https://github.com/jeremyko/ASockLib/blob/master/sample/client_tcp_redis.cpp).

- **If both sides use ASock, call `SetRawMode(true)` on both.** ASock does not detect a
  difference: one side would treat the header as data, or the first 4 bytes of the data as a
  length.
- You always get all bytes that you did not use yet, in one piece. If `SetMaxPacketLen()` bytes
  (64MB by default) or more are left, the connection is closed. So choose a lower limit for a
  server, and use large data piece by piece instead of waiting for all of it.
- `context_ptr->user_data` is for you, for example for the state of your parser. Each connection
  has its own, and ASock releases it when the connection is closed:

  ```cpp
  void OnClientConnected(asock::Context* context_ptr) override {
      context_ptr->user_data = std::make_shared<MyState>();
  }
  // in the other callbacks of this connection
  MyState* state = static_cast<MyState*>(context_ptr->user_data.get());
  ```

- Send a message with one `SendData()` call. If you send its header and its body with two calls,
  the system may delay the second one. `SetSendBatching(true)` and `SetTcpNoDelay(true)` avoid
  that too.
- To close the connection after the last answer, use `DisconnectAfterSendById()`.
- Without inheritance, use `SetCbOnRecvedRawData()`.
- TLS, `SendDataById()`, `OnSendReady()` and the limits work as usual. Files can not be sent, and
  UDP is not supported.

### Let ASock find the end of a message

Many protocols use one of two simple formats. For these, one call replaces `SetRawMode(true)`, and
you get complete messages in `OnRecvedCompleteData()`, like without the raw mode:

```cpp
class LineServer : public asock::ASockTcpServer {
  public:
    LineServer() { SetPacketDelimiter("\n"); } // before running the server
  private:
    // invoked once for every line, without the newline
    bool OnRecvedCompleteData(asock::Context* context_ptr,
                              const char* const data_ptr, size_t len) override {
        const std::string answer = std::string(data_ptr, len) + "\n"; // send it back
        return SendData(context_ptr, answer.data(), answer.length());
    }
};
```

| Every message | Call | You get |
|---|---|---|
| ends with the same bytes | `SetPacketDelimiter("\r\n")` | the message without these bytes |
| contains its length at the same position | `SetPacketLengthField(field)` | the whole message, with its header |

`asock::PacketLengthField` describes where the length is and what it counts:

```cpp
asock::PacketLengthField field;
field.offset = 4; // Modbus TCP : the length is behind the first 4 bytes,
field.size   = 2; // and has 2 bytes. It counts everything behind it.
server.SetPacketLengthField(field);
```

| Member | Default | Meaning |
|---|---|---|
| `offset` | 0 | how many bytes are in front of the length field |
| `size` | 4 | the size of the length field, 1 to 4 bytes |
| `is_little_endian` | `false` | `true`: the least significant byte is the first one |
| `uncounted_len` | `offset + size` | how many bytes of the message the length does not count |

Set `uncounted_len` only if the length does not count exactly what is behind it:

| Protocol | Settings |
|---|---|
| Kafka | the defaults |
| DNS over TCP | `size = 2` |
| MongoDB: the length counts the whole message | `is_little_endian = true`, `uncounted_len = 0` |
| MySQL: a sequence number follows, it is not counted | `size = 3`, `is_little_endian = true`, `uncounted_len = 4` |

- All messages of a connection must have this format, from the first byte. A PostgreSQL client, for
  example, begins with a different message: such a server needs `OnRecvedRawData()`.
- What you send is not changed: add the delimiter or the header yourself.
- The connection is closed if a message is larger than `SetMaxPacketLen()`, or if its length is
  invalid.
- For other formats, such as HTTP, Redis or MQTT, use `OnRecvedRawData()`. For WebSocket, there are
  a [server](websocket-server.md) and a [client](websocket-client.md).
