// Echo server made with ASock.
#include "bench_common.hpp"
#include "asock/asock_tcp_server.hpp"

#if !defined(_WIN32)
#include <netinet/in.h>
#include <netinet/tcp.h>
#endif

int main(int argc, char* argv[]) {
    bench::Args args(argc, argv);
    std::string host = args.Str("host", "127.0.0.1");
    int port = (int)args.Num("port", 19990);
    size_t buffer = args.Num("buffer", 0); // 0 : the default of ASock
    bool nodelay = args.Num("nodelay", 1) != 0;
    bool is_batch = args.Num("batch", 0) != 0; // SetSendBatching()
    size_t threads = args.Num("threads", 0); // SetServerThreadCount(), 0 : not called
    std::string cpus = args.Str("cpus", "");
    args.RejectUnknown();
    bench::PinProcess(cpus);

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
        threads = 1;
#if !defined(__APPLE__)
        threads = asock::GetCpuCoreCount();
#endif
    }
    bench::ServeCommands(is_batch ? "asock_batch" : "asock", threads);
    server.StopServer();
    return EXIT_SUCCESS;
}
