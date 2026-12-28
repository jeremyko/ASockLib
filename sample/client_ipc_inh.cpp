#include <iostream>
#include <string>
#include <cstdlib>
#include <stdio.h>
#include <cassert>
#include "asock/asock_ipc_client.hpp"

///////////////////////////////////////////////////////////////////////////////
class Client : public asock::ASockIpcClient
{
  private:
    bool OnRecvedCompleteData(asock::Context* , const char* const data_ptr, size_t len) override {
        //user specific : - your whole data has arrived.
        std::cout << "server response [" << std::string(data_ptr, len) << "]\n";
        return true;
    }
    void OnDisconnectedFromServer() override {
        std::cout << "server disconnected, terminate client\n";
        Disconnect();
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int argc, char* argv[]) {
    if(argc !=2) {
        std::cout << "usage : " << argv[0] << " ipc_socket_full_path \n\n";
        exit(EXIT_FAILURE);
    }
    Client client;
    if(!client.InitIpcClient(argv[1] )) {
        std::cerr << client.GetLastErrMsg() <<"\n"; 
        exit(EXIT_FAILURE);
    }
    std::cout << "client started" << "\n";
    std::string user_msg;
    while( getline(std::cin, user_msg) && client.IsConnected() ) {
        if(user_msg.empty()) {
            continue;
        }
        if(! client.SendToServer(user_msg.c_str(), user_msg.length()) ) {
            std::cerr << client.GetLastErrMsg() <<"\n"; 
            exit(EXIT_FAILURE);
        }
    }
    std::cout << "client exit...\n";
    exit(EXIT_SUCCESS);
}

