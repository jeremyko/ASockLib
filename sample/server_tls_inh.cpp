#include <cstdlib>
#include <iostream>
#include <cassert>
#include <csignal>
#include "asock/asock_tls_server.hpp"

///////////////////////////////////////////////////////////////////////////////
class Server : public asock::ASockTlsServer {
  public:
    Server(){
        this_instance_ = this; 
    }
    static void SigIntHandler(int signo) {
        if (signo == SIGINT) {
            std::cout << "stop server! \n";
            this_instance_->StopServer();
            exit(EXIT_SUCCESS);
        } else {
            exit(EXIT_FAILURE);
        }
    }
  private:
    static Server* this_instance_ ;
    bool OnRecvedCompleteData(asock::Context* context_ptr, const char* const data_ptr, size_t len ) override  {
        //user specific : - your whole data has arrived.
        std::cout << "recved [" << std::string(data_ptr, len) << "]\n";
        // this is echo server
        if(! SendData(context_ptr, data_ptr, len) ) {
            std::cerr << GetLastErrMsg() <<"\n"; 
            exit(EXIT_FAILURE);
        }
        return true;
    }
    void OnClientConnected(asock::Context* context_ptr) override {
        std::cout << "client connected : socket fd ["<< context_ptr->socket <<"]\n";
    }
    void OnClientDisconnected(asock::Context* context_ptr) override {
        std::cout << "client disconnected : socket fd ["<< context_ptr->socket <<"]\n";
    }
};
Server* Server::this_instance_ = nullptr;

///////////////////////////////////////////////////////////////////////////////
// See sample/readme.md for how to create the files.
int main(int argc, char* argv[]) {
    if(argc != 3) {
        std::cerr << "usage: server_tls_inh cert.pem key.pem\n";
        exit(EXIT_FAILURE);
    }
    std::signal(SIGINT,Server::SigIntHandler);
    asock::TlsServerOptions tls;
    tls.cert_file = argv[1];
    tls.key_file  = argv[2];
    Server server;
    if(!server.RunTlsServer("127.0.0.1", 9990, tls)) {
        std::cerr << server.GetLastErrMsg() <<"\n"; 
        exit(EXIT_FAILURE);
    }
    std::cout << "server started" << "\n";
    while( server.IsServerRunning() ) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    std::cout << "server exit...\n";
    exit(EXIT_SUCCESS);
}

