#include <iostream>
#include <string>
#include <cstdlib>
#include <stdio.h>
#include <cassert>
#include "asock/asock_udp_client.hpp"

// The buffer must be large enough to hold the entire data.
#define DEFAULT_PACKET_SIZE 1024
///////////////////////////////////////////////////////////////////////////////
class Client {
  public:
    bool IntUdpClient() {
        //register callbacks
        using std::placeholders::_1;
        using std::placeholders::_2;
        using std::placeholders::_3;
        client_.SetCbOnRecvedCompletePacket(std::bind(
                        &Client::OnRecvedCompleteData, this, _1, _2, _3));
        // In case of UDP, you need to know the maximum receivable size in advance and allocate a buffer.
        if(!client_.InitUdpClient("127.0.0.1", 9990, DEFAULT_PACKET_SIZE )){
            std::cerr << client_.GetLastErrMsg() <<"\n"; 
            return false;
        }
        return true;
    }
    bool SendToServer(const char* data, size_t len) {
        return client_.SendToServer(data, len);
    }
    bool IsConnected(){
        return client_.IsConnected();
    }
    std::string GetLastErrMsg(){
        return  client_.GetLastErrMsg();
    }
  private:
    asock::ASockUdpClient client_ ; //composite usage
    bool OnRecvedCompleteData(asock::Context* , const char* const data_ptr, size_t len) {
        //user specific : your whole data has arrived.
        std::cout << "server response [" << std::string(data_ptr, len) << "]\n";
        return true;
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int , char* []) {
    Client client;
    if(!client.IntUdpClient()){
        exit(EXIT_FAILURE);
    }
    std::string user_msg;
    std::cout << "client started" << "\n";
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

