# Sending files (TCP, TLS, IPC)

Servers use `SendFileById()`, clients `SendFileToServer()`. The file is sent in small pieces,
so it is never completely in memory, and you can send packets meanwhile.

```cpp
// the sender, here a client
client.SendFileToServer("logs/app.log"); // returns immediately, the file is sent later

void OnFileSent(asock::Context*, const asock::FileInfo& file, bool is_ok) override {
    // is_ok : the peer has saved the complete file.path
}
```

```cpp
// the receiver, here a server
std::string OnFileOffered(asock::Context*, const asock::FileInfo& file) override {
    if (file.size > MAX_FILE_SIZE) {
        return "";                       // refuse it
    }
    return "received/" + file.name;      // save it here, the folder must exist
}
void OnFileReceived(asock::Context*, const asock::FileInfo& file, bool is_ok) override {
    // is_ok : the complete file is at file.path. Otherwise nothing is left of it.
}
```

Complete programs: [server_tcp_file.cpp](https://github.com/jeremyko/ASockLib/blob/master/sample/server_tcp_file.cpp), [client_tcp_file.cpp](https://github.com/jeremyko/ASockLib/blob/master/sample/client_tcp_file.cpp).

- All files are refused unless the receiver implements `OnFileOffered()` (or
  `SetCbOnFileOffered()`).
- Both sides need asock 2.4.0 or later. A former version closes the connection.
- The peer chooses `file.name`. It never contains a folder, but **an existing file with the
  same name is replaced**. Two clients that both send `app.log` would overwrite each other's
  file. To avoid this, return a different folder for each client in `OnFileOffered()`, for
  example `"received/" + user_name + "/" + file.name`. The folders must exist.
- Do not change the file, and do not call `Disconnect()` before `OnFileSent()` was invoked.
- Packets do not wait for files: a packet that you send after a file may arrive before it.
- If the connection is lost, the file is not resumed. Send it again.
