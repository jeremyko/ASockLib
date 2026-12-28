#include <iostream>
#include <string>
#include <cstdlib>
#include <stdio.h>
#include <cassert>
#include "asock/asock_udp_client.hpp"

// The buffer must be large enough to hold the entire data.
#define DEFAULT_PACKET_SIZE 1024
///////////////////////////////////////////////////////////////////////////////
class Client : public asock::ASockUdpClient {
  private:
    bool OnRecvedCompleteData(asock::Context* ,const char* const data_ptr, size_t len) override {
        //user specific : - your whole data has arrived.
        std::cout << "server response [" << std::string(data_ptr, len) << "]\n";
        return true;
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int , char* []) {
    Client client;
    // In case of UDP, you need to know the maximum receivable size in advance and allocate a buffer.
    if(!client.InitUdpClient("127.0.0.1", 9990, DEFAULT_PACKET_SIZE  ) ) {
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
    }//while
    std::cout << "client exit...\n";
    exit(EXIT_SUCCESS);
}

