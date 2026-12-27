#include <iostream>
#include <string>
#include <cstdlib>
#include <stdio.h>
#include <cassert>
#include <csignal>
#include "asock/asock_tls_client.hpp"

///////////////////////////////////////////////////////////////////////////////
class Client : public asock::ASockTlsClient {
  public:
    Client(){
        this_instance_ = this;
    }
    static void SigIntHandler(int signo) {
        if (signo == SIGINT) {
            std::cout << "stop client\n";
            this_instance_->Disconnect();
            exit(EXIT_SUCCESS);
        } else {
            exit(EXIT_FAILURE);
        }
    }
  private:
    static Client* this_instance_ ;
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

Client* Client::this_instance_ = nullptr;

///////////////////////////////////////////////////////////////////////////////
// See sample/readme.md for how to create the file.
int main(int argc, char* argv[]) {
    if(argc != 3) {
        std::cerr << "usage: client_tls_inh ca.pem server_name\n";
        exit(EXIT_FAILURE);
    }
    std::signal(SIGINT,Client::SigIntHandler);
    asock::TlsClientOptions tls;
    tls.ca_file     = argv[1];
    tls.server_name = argv[2]; // the certificate of the server must contain it
    Client client;
    if(!client.InitTlsClient("127.0.0.1", 9990, tls) ) {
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
    } //while
    std::cout << "client exit...\n";
    exit(EXIT_SUCCESS);
}

