#include <cstdlib>
#include <iostream>
#include <cassert>
#include <csignal>
#include "asock/asock_udp_server.hpp"

volatile std::sig_atomic_t is_stop_requested = 0;
void SigIntHandler(int) { is_stop_requested = 1; }

// The buffer must be large enough to hold the entire data.
#define DEFAULT_PACKET_SIZE 1024
///////////////////////////////////////////////////////////////////////////////
class Server {
  public:
    bool RunUdpServer() {
        //register callbacks
        server_.SetCbOnRecvedCompletePacket(
                        std::bind( &Server::OnRecvedCompleteData, this,
                                std::placeholders::_1, std::placeholders::_2,
                                std::placeholders::_3));
        // In case of UDP, you need to know the maximum receivable size in advance 
        // and allocate a buffer.
        if(!server_.RunUdpServer("127.0.0.1", 9990, DEFAULT_PACKET_SIZE )) {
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
        return server_.GetLastErrMsg();
    }
    asock::ASockUdpServer server_ ; //composite usage
  private:
    bool OnRecvedCompleteData(asock::Context* context_ptr,const char* const data_ptr, size_t len) {
        //user specific : your whole data has arrived. 
        std::cout << "recved [" << std::string(data_ptr, len) << "]\n";
        //this is echo server
        if(! server_.SendData(context_ptr, data_ptr, len) ) {
            std::cerr << GetLastErrMsg() <<"\n"; 
            return false; // the server keeps running
        }
        return true;
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int , char* []) {
    std::signal(SIGINT,SigIntHandler);
    Server server;
    if(!server.RunUdpServer()){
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

