#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <csignal>
#include "asock/asock_tcp_server.hpp"

const size_t MB          = 1000000;
const size_t STREAM_SIZE = 200 * MB;
const size_t CHUNK_SIZE  = 50000;

volatile std::sig_atomic_t is_stop_requested = 0;
void SigIntHandler(int) { is_stop_requested = 1; }

///////////////////////////////////////////////////////////////////////////////
// Sends 200 MB to every client, but keeps only about 1 MB for each of them in memory.
class Server : public asock::ASockTcpServer {
  public:
    Server(){
        SetMaxPendingSendSize(MB); // SendData() refuses more than that
    }
  private:
    struct Stream {
        std::string packet;               // the next one : 'D' + data, or 'E' + checksum
        uint32_t    random     {1};
        uint32_t    checksum   {2166136261u};
        size_t      made_len   {0};
        size_t      paused_cnt {0};
        size_t      max_waiting {0};      // the largest amount of data that was in memory
        bool        is_ended   {false};
    };
    std::mutex streams_lock_;             // the callbacks of different clients run at the same time
    std::map<uint64_t, std::shared_ptr<Stream>> streams_; // key : connection_id

    void OnClientConnected(asock::Context* context_ptr) override {
        std::shared_ptr<Stream> stream = std::make_shared<Stream>();
        MakeNextPacket(*stream);
        {
            std::lock_guard<std::mutex> lock(streams_lock_);
            streams_[context_ptr->connection_id] = stream;
        }
        SendMore(context_ptr, *stream);
    }
    void OnClientDisconnected(asock::Context* context_ptr) override {
        std::lock_guard<std::mutex> lock(streams_lock_);
        streams_.erase(context_ptr->connection_id);
    }
    // A packet was refused before, now there is room again.
    void OnSendReady(asock::Context* context_ptr) override {
        std::shared_ptr<Stream> stream;
        {
            std::lock_guard<std::mutex> lock(streams_lock_);
            stream = streams_[context_ptr->connection_id];
        }
        SendMore(context_ptr, *stream);
    }

    // The callbacks of one client never run at the same time : its stream needs no lock.
    void SendMore(asock::Context* context_ptr, Stream& stream) {
        while(!stream.packet.empty()) {
            if(!SendData(context_ptr, stream.packet.data(), stream.packet.length())) {
                size_t waiting = 0;
                GetPendingSendSizeById(context_ptr->connection_id, &waiting);
                stream.max_waiting = std::max<size_t>(stream.max_waiting, waiting);
                stream.paused_cnt++;
                return; // OnSendReady() sends the same packet again
            }
            if(stream.made_len % (20 * MB) == 0) {
                PrintProgress(context_ptr, stream);
            }
            MakeNextPacket(stream);
        }
    }
    // Replace this with your data : read a file, a database, a camera...
    static void MakeNextPacket(Stream& stream) {
        if(stream.is_ended) {
            stream.packet.clear();
            return;
        }
        if(stream.made_len == STREAM_SIZE) {
            stream.packet = "E" + std::to_string(stream.checksum);
            stream.is_ended = true;
            return;
        }
        stream.packet.assign(1, 'D');
        for(size_t i = 0; i < CHUNK_SIZE; i++) {
            stream.random = stream.random * 1664525 + 1013904223;
            const unsigned char byte = static_cast<unsigned char>(stream.random >> 24);
            stream.checksum = (stream.checksum ^ byte) * 16777619; // FNV-1a
            stream.packet += static_cast<char>(byte);
        }
        stream.made_len += CHUNK_SIZE;
    }
    static void PrintProgress(asock::Context* context_ptr, const Stream& stream) {
        if(stream.is_ended) {
            printf("client %d : done\n", static_cast<int>(context_ptr->connection_id));
            return;
        }
        printf("client %d : sent %3d MB, paused %d times, at most %.1f MB waited in memory\n",
               static_cast<int>(context_ptr->connection_id),
               static_cast<int>(stream.made_len / MB),
               static_cast<int>(stream.paused_cnt),
               static_cast<double>(stream.max_waiting) / MB);
    }
};

///////////////////////////////////////////////////////////////////////////////
int main() {
    std::signal(SIGINT,SigIntHandler);
    Server server;
    if(!server.RunTcpServer("127.0.0.1", 9990)) {
        std::cerr << server.GetLastErrMsg() <<"\n";
        exit(EXIT_FAILURE);
    }
    std::cout << "server started" << std::endl;
    while( server.IsServerRunning() && !is_stop_requested ) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.StopServer();
    std::cout << "server exit...\n";
    exit(EXIT_SUCCESS);
}
