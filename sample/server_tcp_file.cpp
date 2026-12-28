#include <cstdlib>
#include <iostream>
#include <string>
#include <csignal>
#include "asock/asock_tcp_server.hpp"

const uint64_t MAX_FILE_SIZE = 1000000000; // 1 GB

volatile std::sig_atomic_t is_stop_requested = 0;
void SigIntHandler(int) { is_stop_requested = 1; }

///////////////////////////////////////////////////////////////////////////////
// Receives files and saves them in a folder.
class Server : public asock::ASockTcpServer {
  public:
    explicit Server(const std::string& folder) : folder_(folder) {}
  private:
    std::string folder_;

    // Without this function, all files are refused.
    std::string OnFileOffered(asock::Context*, const asock::FileInfo& file) override {
        if(file.size > MAX_FILE_SIZE) {
            std::cout << "refused [" << file.name << "] : too large\n";
            return "";
        }
        // The name never contains a folder. A file with the same name is replaced.
        return folder_ + "/" + file.name;
    }
    void OnFileReceived(asock::Context*, const asock::FileInfo& file, bool is_ok) override {
        if(is_ok) {
            std::cout << "saved [" << file.path << "] " << file.size << " bytes\n";
        } else {
            std::cout << "failed [" << file.path << "] : " << GetLastErrMsg() << "\n";
        }
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int argc, char* argv[]) {
    if(argc != 2) {
        std::cerr << "usage: server_tcp_file folder\n";
        exit(EXIT_FAILURE);
    }
    std::signal(SIGINT,SigIntHandler);
    Server server(argv[1]);
    if(!server.RunTcpServer("127.0.0.1", 9990)) {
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
