#include <cstdlib>
#include <iostream>
#include <string>
#include "asock/asock_websocket_client.hpp"

// A client for server_websocket_inh, or for any other server : see the usage below.

///////////////////////////////////////////////////////////////////////////////
class Client : public asock::ASockWebSocketClient {
  public:
    ~Client() override {
        Disconnect();
    }
  private:
    // Also after it has connected again. This is the place for a login.
    void OnConnectedToServer() override {
        std::cout << "connected\n";
    }
    // One complete message
    bool OnRecvedCompleteData(asock::Context* context_ptr, const char* const data_ptr,
                              size_t len) override {
        if (IsTextMessage(context_ptr)) {
            std::cout << std::string(data_ptr, len) << "\n";
        } else {
            std::cout << "binary message, " << len << " bytes\n";
        }
        return true;
    }
    void OnDisconnectedFromServer() override {
        std::cout << "disconnected : " << GetWebSocketCloseCode() << " "
                  << GetWebSocketCloseReason() << "\n";
    }
    void OnError(const asock::ErrorInfo& error) override {
        std::cerr << error.msg << "\n";
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int argc, char* argv[]) {
    if (argc > 2) {
        std::cerr << "usage: client_websocket_inh [ws://host:port/path]\n";
        exit(EXIT_FAILURE);
    }
    Client client;
    client.SetAutoPing(30);
    client.SetAutoReconnect(1000, 30000);
    if (!client.InitWebSocketClient(argc == 2 ? argv[1] : "ws://127.0.0.1:9990/chat?name=cpp")) {
        std::cerr << client.GetLastErrMsg() << "\n";
        exit(EXIT_FAILURE);
    }
    std::string user_msg; // must be UTF-8
    while (getline(std::cin, user_msg)) {
        if (!user_msg.empty() && !client.SendTextToServer(user_msg.data(), user_msg.length())) {
            std::cerr << client.GetLastErrMsg() << "\n";
        }
    }
    client.Disconnect();
    std::cout << "client exit...\n";
    exit(EXIT_SUCCESS);
}
