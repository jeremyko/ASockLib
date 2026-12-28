#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include "asock/asock_tcp_client.hpp"

const size_t MB = 1000000;

///////////////////////////////////////////////////////////////////////////////
// Receives a stream slowly. It is used piece by piece, and never completely in memory.
class Client : public asock::ASockTcpClient {
  public:
    std::atomic<bool> is_done_ {false};
    std::atomic<bool> is_ok_ {false};
  private:
    size_t   received_len_ {0};
    uint32_t checksum_     {2166136261u};

    // The first byte tells what it is. 'D' : data, 'E' : the end, with the checksum
    bool OnRecvedCompleteData(asock::Context* , const char* const data_ptr, size_t len) override {
        if(len > 0 && data_ptr[0] == 'D') {
            UseData(data_ptr + 1, len - 1);
        } else if(len > 0 && data_ptr[0] == 'E') {
            is_ok_ = std::string(data_ptr + 1, len - 1) == std::to_string(checksum_);
            printf("received all, checksum %s\n", is_ok_ ? "ok" : "is wrong");
            is_done_ = true;
        }
        return true;
    }
    void UseData(const char* data_ptr, size_t len) {
        for(size_t i = 0; i < len; i++) {
            checksum_ = (checksum_ ^ static_cast<unsigned char>(data_ptr[i])) * 16777619;
        }
        received_len_ += len;
        if(received_len_ % (2 * MB) == 0) {
            // Pretend to be slow. The server notices it, and sends more slowly.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if(received_len_ % (20 * MB) == 0) {
            printf("received %3d MB\n", static_cast<int>(received_len_ / MB));
        }
    }
    void OnDisconnectedFromServer() override {
        std::cout << "server disconnected\n";
        is_done_ = true;
    }
};

///////////////////////////////////////////////////////////////////////////////
int main() {
    Client client;
    if(!client.InitTcpClient("127.0.0.1", 9990) ) {
        std::cerr << client.GetLastErrMsg() <<"\n";
        exit(EXIT_FAILURE);
    }
    while(!client.is_done_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    client.Disconnect();
    exit(client.is_ok_ ? EXIT_SUCCESS : EXIT_FAILURE);
}
