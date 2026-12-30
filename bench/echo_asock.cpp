// Echo server made with ASock.
#include "bench_common.hpp"
#include "asock/asock_tcp_server.hpp"
#include "asock/asock_udp_server.hpp"

#if !defined(_WIN32)
#include <netinet/in.h>
#include <netinet/tcp.h>
#endif

// --udp 1
int RunUdp(const std::string& host, int port, size_t buffer, size_t threads) {
    asock::ASockUdpServer server;
    if (threads > 0) {
        server.SetServerThreadCount(threads);
    }
    server.SetSocketBufferSize(0, bench::UDP_RECV_BUFFER_LEN);
    server.SetCbOnRecvedCompletePacket(
        [&server](asock::Context* ctx, const char* const data, size_t len) {
            server.SendData(ctx, data, len);
            return true;
        });
    if (!server.RunUdpServer(host.c_str(), port, buffer == 0 ? bench::MAX_DATAGRAM_LEN : buffer)) {
        std::cerr << "error: " << server.GetLastErrMsg() << "\n";
        return EXIT_FAILURE;
    }
#if defined(_WIN32)
    threads = threads == 0 ? asock::GetCpuCoreCount() : threads;
#else
    threads = 1; // always
#endif
    bench::ServeCommands("asock udp", threads);
    server.StopServer();
    return EXIT_SUCCESS;
}

int main(int argc, char* argv[]) {
    bench::Args args(argc, argv);
    std::string host = args.Str("host", "127.0.0.1");
    int port = (int)args.Num("port", 19990);
    size_t buffer = args.Num("buffer", 0); // 0 : the default of ASock
    bool nodelay = args.Num("nodelay", 1) != 0;
    bool is_batch = args.Num("batch", 0) != 0; // SetSendBatching()
    size_t threads = args.Num("threads", 0); // SetServerThreadCount(), 0 : not called
    bool is_udp = args.Num("udp", 0) != 0;
    std::string cpus = args.Str("cpus", "");
    args.RejectUnknown();
    bench::PinProcess(cpus);
    if (is_udp) {
        return RunUdp(host, port, buffer, threads);
    }

    if (buffer == 0) {
        buffer = asock::DEFAULT_BUFFER_SIZE;
    }
    asock::ASockTcpServer server;
    server.SetSendBatching(is_batch);
    if (threads > 0) {
        server.SetServerThreadCount(threads);
    }
    server.SetCbOnRecvedCompletePacket(
        [&server](asock::Context* ctx, const char* const data, size_t len) {
            // This fails when the load generator has just disconnected : nothing to do.
            server.SendData(ctx, data, len);
            return true;
        });
    server.SetCbOnClientConnected([nodelay](asock::Context* ctx) {
        if (nodelay) {
            int on = 1;
            if (setsockopt(ctx->socket, IPPROTO_TCP, TCP_NODELAY, (const char*)&on, sizeof(on)) != 0) {
                std::cerr << "TCP_NODELAY failed\n";
            }
        }
    });
    server.SetCbOnClientDisconnected([](asock::Context*) {});

    if (!server.RunTcpServer(host.c_str(), port, buffer)) {
        std::cerr << "error: " << server.GetLastErrMsg() << "\n";
        return EXIT_FAILURE;
    }
    if (threads == 0) { // the default of ASock
        threads = asock::GetCpuCoreCount();
    }
    bench::ServeCommands(is_batch ? "asock_batch" : "asock", threads);
    server.StopServer();
    return EXIT_SUCCESS;
}
