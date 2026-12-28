#include <cstdlib>
#include <iostream>
#include <cassert>
#include <csignal>
#include "asock/asock_ipc_server.hpp"

volatile std::sig_atomic_t is_stop_requested = 0;
void SigIntHandler(int) { is_stop_requested = 1; }

///////////////////////////////////////////////////////////////////////////////
class Server : public asock::ASockIpcServer {
  private:
    bool OnRecvedCompleteData(asock::Context* context_ptr, 
                              const char* const  data_ptr, size_t len ) override {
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
int main(int argc, char* argv[]) {
    if(argc !=2) {
        std::cout << "usage : " << argv[0] << " ipc_socket_full_path \n\n";
        exit(EXIT_FAILURE);
    }
    std::signal(SIGINT,SigIntHandler);
    Server server; 
    if(!server.RunIpcServer(argv[1])) {
        std::cerr << server.GetLastErrMsg() <<"\n"; 
        exit(EXIT_FAILURE);
    }std::cout << "server started" << "\n";
    while( server.IsServerRunning() && !is_stop_requested ) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.StopServer();
    std::cout << "server exit...\n";
    exit(EXIT_SUCCESS);
}

