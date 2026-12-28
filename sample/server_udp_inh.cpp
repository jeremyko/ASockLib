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
class Server : public asock::ASockUdpServer {
  private:
    bool OnRecvedCompleteData(asock::Context* context_ptr,const char* const data_ptr, size_t len) override {
        //user specific : - your whole data has arrived.
        std::cout << "recved [" << std::string(data_ptr, len) << "]\n";
        // this is echo server
        if(! SendData(context_ptr, data_ptr, len) ) {
            std::cerr << GetLastErrMsg() <<"\n"; 
            return false; // the server keeps running
        }
        return true;
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int , char* []) {
    std::signal(SIGINT,SigIntHandler);
    Server echoserver;
    // In case of UDP, you need to know the maximum receivable size in advance and allocate a buffer.
    if(!echoserver.RunUdpServer("127.0.0.1", 9990, DEFAULT_PACKET_SIZE )) {
        std::cerr << echoserver.GetLastErrMsg() <<"\n"; 
        exit(EXIT_FAILURE);
    }
    std::cout << "server started" << "\n";
    while( echoserver.IsServerRunning() && !is_stop_requested ) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    echoserver.StopServer();
    std::cout << "server exit...\n";
    exit(EXIT_SUCCESS);
}

