# Host names and IP addresses

Clients accept a host name, an IPv4 or an IPv6 address:

```cpp
client.InitTcpClient("chat.example.com", 9990);
client.InitTcpClient("192.168.0.5", 9990);
client.InitTcpClient("2001:db8::5", 9990);
```

- A name can have several addresses. If the first one does not answer within 0.25 seconds, the
  next one is tried too, and the first connection that succeeds is used.
- The timeout of `InitTcpClient()` and `InitTlsClient()` includes looking up the name.
- UDP cannot know whether an address answers. `InitUdpClient()` uses the first IPv4 address of
  the name, or an IPv6 one if there is no other.

Servers need an IP address, it decides who can connect:

| Address | Clients |
|---|---|
| `"127.0.0.1"`, `"::1"` | only programs on the same computer |
| `"0.0.0.0"` | IPv4, all network interfaces |
| `"::"` | IPv6 and IPv4, all network interfaces |

On Windows, one server with `"::"` and another one with `"0.0.0.0"` can use the same port
without an error. Only one of them then gets the IPv4 clients, so do not start both.

A server can ask who the client is, for example to write a log or to block an address:

```cpp
void OnClientConnected(asock::Context* context_ptr) override {
    std::string ip;
    int port = 0;
    if (GetClientAddress(context_ptr, &ip, &port)) {
        std::cout << ip << " port " << port << "\n"; // 192.168.0.5 port 50123
    }
}
```

- It works in all callbacks of a TCP, TLS, WebSocket or UDP server, also in
  `OnClientDisconnected()`. For UDP, it is the sender of the packet.
- An IPv4 client is always shown like `192.168.0.5`, also by a server with `"::"`.
- Behind a reverse proxy, this is the address of the proxy.
