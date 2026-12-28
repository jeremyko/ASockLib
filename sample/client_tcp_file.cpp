#include <atomic>
#include <cstdlib>
#include <iostream>
#include "asock/asock_tcp_client.hpp"

///////////////////////////////////////////////////////////////////////////////
// Sends files, and waits until the server has saved or refused all of them.
class Client : public asock::ASockTcpClient {
  public:
    std::atomic<int> saved_cnt_ {0};
    std::atomic<int> failed_cnt_ {0};
  private:
    // Invoked once for every file, also if the connection is lost.
    void OnFileSent(asock::Context*, const asock::FileInfo& file, bool is_ok) override {
        std::cout << (is_ok ? "saved by the server [" : "not saved [") << file.path << "]\n";
        if(is_ok) {
            saved_cnt_++;
        } else {
            failed_cnt_++;
        }
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int argc, char* argv[]) {
    if(argc < 2) {
        std::cerr << "usage: client_tcp_file file...\n";
        exit(EXIT_FAILURE);
    }
    Client client;
    if(!client.InitTcpClient("127.0.0.1", 9990) ) {
        std::cerr << client.GetLastErrMsg() <<"\n";
        exit(EXIT_FAILURE);
    }
    const int file_cnt = argc - 1;
    for(int i = 1; i <= file_cnt; i++) {
        // Returns immediately, the file is sent later.
        if(!client.SendFileToServer(argv[i])) {
            std::cerr << client.GetLastErrMsg() <<"\n";
            client.failed_cnt_++;
        }
    }
    while(client.saved_cnt_ + client.failed_cnt_ < file_cnt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    client.Disconnect(); // not before all results have arrived
    exit(client.failed_cnt_ == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
}
