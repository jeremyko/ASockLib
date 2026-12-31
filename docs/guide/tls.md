# Encryption (TLS)

`ASockTlsServer` and `ASockTlsClient` work like the TCP classes, but encrypt everything,
and the client verifies that it is connected to the right server. They need
[OpenSSL](https://www.openssl.org) 3.0 or later, see "Building with TLS" below.

```cpp
#include "asock/asock_tls_server.hpp"

asock::TlsServerOptions tls;
tls.cert_file = "cert.pem"; // the certificate, followed by the intermediate ones
tls.key_file  = "key.pem";  // its private key, without a passphrase

asock::ASockTlsServer server;
if (!server.RunTlsServer("0.0.0.0", 9990, tls)) {
    std::cerr << server.GetLastErrMsg() << "\n"; // for example : the key is not usable
}
```

```cpp
#include "asock/asock_tls_client.hpp"

asock::TlsClientOptions tls;
tls.ca_file = "ca.pem"; // leave it empty to use the CAs that the system trusts

asock::ASockTlsClient client; // the certificate of the server must contain this name :
if (!client.InitTlsClient("chat.example.com", 9990, tls)) {
    std::cerr << client.GetLastErrMsg() << "\n"; // for example : hostname mismatch
}
```

Sending, the callbacks and all other functions are the same as for TCP.
Complete programs: [server_tls_inh.cpp](https://github.com/jeremyko/ASockLib/blob/master/sample/server_tls_inh.cpp), [client_tls_inh.cpp](https://github.com/jeremyko/ASockLib/blob/master/sample/client_tls_inh.cpp).

- `InitTlsClient()` returns `true` after the certificate was verified. There is no fallback
  to unencrypted data.
- `OnClientConnected()` is called after the TLS handshake is completed. Clients that do not
  complete it within 10 seconds (`tls.handshake_timeout_secs`) are disconnected, and no
  callback is called for them.
- TLS 1.2 and 1.3 are supported. Client certificates (mTLS) are not.
- The files are read by `RunTlsServer()`. To use a renewed certificate, stop the server and
  run it again.
- `tls.is_verify_server = false` turns the verification off. Anyone can then pretend to be
  your server: use it only for tests.

## Building with TLS

**1. Install OpenSSL 3.0 or later** (headers and libraries)

| OS | Command | CMake option |
|---|---|---|
| Ubuntu 22.04+, Debian 12+ | `sudo apt install libssl-dev` | |
| Fedora, RHEL 9+ | `sudo dnf install openssl-devel` | |
| macOS | `brew install openssl` | `-DOPENSSL_ROOT_DIR="$(brew --prefix openssl)"` |
| Windows | `vcpkg install openssl:x64-windows` | `-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake` |

If CMake prints `Could NOT find OpenSSL`, check the option in the last column.
Older systems such as Ubuntu 20.04 only have OpenSSL 1.1.1, which is not supported.

**2. Link `asock::tls`**, it also links OpenSSL

With an installed asock (option 3 or 4 of [Getting started](getting-started.md)):

```
find_package(asock CONFIG REQUIRED COMPONENTS tls)
target_link_libraries(yours PRIVATE asock::tls)
```

With FetchContent (option 2):

```
set(JEREMYKO_ASOCK_TLS ON CACHE BOOL "" FORCE) # before fetchcontent_makeavailable
target_link_libraries(yours PRIVATE asock::tls)
```

If you copied the headers (option 1), link OpenSSL yourself: `-lssl -lcrypto`

## Certificates

- All files are PEM. `cert_file` must contain the full chain (certbot: `fullchain.pem`).
- `ca_file` empty: the trust store of the system is used. Set it only for a private CA, it
  then replaces the trust store.
- The certificate of the server must contain the host name or IP address that is given to
  `InitTlsClient()`. If it contains another one, set `server_name` to that, for example to
  connect to `"10.0.0.5"` with a certificate for `chat.example.com`.
