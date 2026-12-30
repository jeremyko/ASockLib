#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include "asock/asock_websocket_server.hpp"

// A chat server. Open client_websocket.html in one or more browser windows.

volatile std::sig_atomic_t is_stop_requested = 0;
void SigIntHandler(int) { is_stop_requested = 1; }

///////////////////////////////////////////////////////////////////////////////
class Server : public asock::ASockWebSocketServer {
  public:
    ~Server() override {
        StopServer();
    }
  private:
    // One for each connection, see Context::user_data
    struct User {
        std::string name;
    };

    // Every web page can try to connect. This server is only for the browsers of this computer.
    static bool IsAllowedOrigin(const std::string& origin) {
        // Not a browser, or client_websocket.html was opened as a file. Do not allow "null" in a
        // real server : other web pages can send it too.
        if (origin.empty() || origin == "null") {
            return true;
        }
        for (const std::string host : {"http://127.0.0.1", "http://localhost"}) {
            // Compare the whole name, only a port may follow : http://localhost.example.com is
            // another computer.
            if (origin == host || origin.compare(0, host.length() + 1, host + ":") == 0) {
                return true;
            }
        }
        return false;
    }

    bool OnWebSocketRequest(asock::Context* context_ptr,
                            const asock::WebSocketRequest& request) override {
        const std::string origin = request.GetHeader("Origin");
        if (!IsAllowedOrigin(origin)) {
            std::cout << "refused : " << origin << "\n";
            return false;
        }
        std::shared_ptr<User> user = std::make_shared<User>();
        const std::string prefix = "/chat?name=";
        if (request.path.compare(0, prefix.length(), prefix) == 0) {
            user->name = request.path.substr(prefix.length()); // still percent-encoded
        }
        context_ptr->user_data = user;
        return true;
    }

    void OnClientConnected(asock::Context* context_ptr) override {
        const std::string welcome = "* welcome. " + std::to_string(GetCountOfClients()) +
                                    " client(s) connected";
        SendText(context_ptr, welcome.data(), welcome.length());
    }

    void OnClientDisconnected(asock::Context* ) override {
        const std::string text = "* somebody has left";
        SendTextToAll(text.data(), text.length());
    }

    // One complete message
    bool OnRecvedCompleteData(asock::Context* context_ptr, const char* const data_ptr,
                              size_t len) override {
        if (!IsTextMessage(context_ptr)) {
            return SendBinary(context_ptr, data_ptr, len);
        }
        const User* user = static_cast<User*>(context_ptr->user_data.get());
        const std::string text = user->name + " : " + std::string(data_ptr, len);
        std::cout << text << "\n";
        SendTextToAll(text.data(), text.length());
        return true;
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int , char* []) {
    std::signal(SIGINT,SigIntHandler);
    Server server;
    server.SetMaxPacketLen(64 * 1024);
    if(!server.RunWebSocketServer("127.0.0.1", 9990 )) {
        std::cerr << server.GetLastErrMsg() <<"\n";
        exit(EXIT_FAILURE);
    }
    std::cout << "server started : ws://127.0.0.1:9990" << "\n";
    while( server.IsServerRunning() && !is_stop_requested ) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.StopServer();
    std::cout << "server exit...\n";
    exit(EXIT_SUCCESS);
}
