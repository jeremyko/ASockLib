#include <cstdlib>
#include <iostream>
#include <cassert>
#include <csignal>
#include "asock/asock_tls_server.hpp"

volatile std::sig_atomic_t is_stop_requested = 0;
void SigIntHandler(int) { is_stop_requested = 1; }

///////////////////////////////////////////////////////////////////////////////
class Server : public asock::ASockTlsServer {
  private:
    bool OnRecvedCompleteData(asock::Context* context_ptr, const char* const data_ptr, size_t len ) override  {
        //user specific : - your whole data has arrived.
        std::cout << "recved [" << std::string(data_ptr, len) << "]\n";
        // this is echo server
        if(! SendData(context_ptr, data_ptr, len) ) {
            std::cerr << GetLastErrMsg() <<"\n"; 
            return false; // the server keeps running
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

///////////////////////////////////////////////////////////////////////////////
// See sample/readme.md for how to create the files.
int main(int argc, char* argv[]) {
    if(argc != 3) {
        std::cerr << "usage: server_tls_inh cert.pem key.pem\n";
        exit(EXIT_FAILURE);
    }
    std::signal(SIGINT,SigIntHandler);
    asock::TlsServerOptions tls;
    tls.cert_file = argv[1];
    tls.key_file  = argv[2];
    Server server;
    if(!server.RunTlsServer("127.0.0.1", 9990, tls)) {
        std::cerr << server.GetLastErrMsg() <<"\n"; 
        exit(EXIT_FAILURE);
    }
    std::cout << "server started" << "\n";
    while( server.IsServerRunning() && !is_stop_requested ) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.StopServer();
    std::cout << "server exit...\n";
    exit(EXIT_SUCCESS);
}

