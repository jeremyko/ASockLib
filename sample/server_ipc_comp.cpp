#include <cstdlib>
#include <iostream>
#include <cassert>
#include <csignal>
#include "asock/asock_ipc_server.hpp"

volatile std::sig_atomic_t is_stop_requested = 0;
void SigIntHandler(int) { is_stop_requested = 1; }

///////////////////////////////////////////////////////////////////////////////
class Server {
  public:
    bool InitIpcServer(const char* ipc_sock_path) {
        using std::placeholders::_1;
        using std::placeholders::_2;
        using std::placeholders::_3;
        //register callbacks
        server_.SetCbOnRecvedCompletePacket(std::bind( 
                                &Server::OnRecvedCompleteData, this, _1,_2,_3));
        server_.SetCbOnClientConnected      (std::bind( 
                                &Server::OnClientConnected, this, _1));
        server_.SetCbOnClientDisconnected   (std::bind( 
                                &Server::OnClientDisconnected, this, _1));

        if(!server_.RunIpcServer(ipc_sock_path)) {
            std::cerr << server_.GetLastErrMsg() <<"\n"; 
            return false;
        }
        return true;
    }
    bool IsServerRunning(){
        return server_.IsServerRunning();
    }
    void StopServer() {
        server_.StopServer();
    }
    std::string GetLastErrMsg(){
        return  server_.GetLastErrMsg();
    }
  private:
    asock::ASockIpcServer server_ ; //composite usage
  private:
    bool OnRecvedCompleteData(asock::Context* context_ptr,
                              const char* const data_ptr, size_t len ) {
        //user specific : your whole data has arrived.
        // this is echo server
        std::cout << "recved [" << std::string(data_ptr, len) << "]\n";
        if(! server_.SendData(context_ptr, data_ptr, len) ) {
            std::cerr << GetLastErrMsg() <<"\n"; 
            return false; // the server keeps running
        }
        return true;
    }
    void OnClientConnected(asock::Context* context_ptr) {
        std::cout << "client connected : socket fd ["<< context_ptr->socket <<"]\n";
    }
    void OnClientDisconnected(asock::Context* context_ptr) {
        std::cout << "client disconnected : socket fd ["<< context_ptr->socket <<"]\n";
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int argc, char* argv[]) {
    if(argc !=2) {
        std::cerr << "usage : " << argv[0] << " ipc_socket_full_path \n\n";
        exit(EXIT_FAILURE);
    }
    std::signal(SIGINT,SigIntHandler);
    Server server; 
    if(!server.InitIpcServer(argv[1])) {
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

