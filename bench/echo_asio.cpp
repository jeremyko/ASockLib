// Echo server made with standalone Asio.
// It does the same work as echo_asock : reads as much as fits in the buffer,
// splits it into messages by the 4 byte header, and answers every message
// with its own send.
// --batch 1 : answers all messages in the buffer with one send.
#include "bench_common.hpp"
#include <asio.hpp>
#include <memory>
#include <thread>

using asio::ip::tcp;

class Session : public std::enable_shared_from_this<Session> {
  public:
    Session(tcp::socket socket, size_t buffer, bool is_batch)
        : socket_(std::move(socket)), buffer_(buffer), is_batch_(is_batch) {
        asio::error_code ignored;
        socket_.non_blocking(true, ignored);
    }
    // There is only one outstanding operation at a time, so no strand is needed.
    void Process() {
        while (true) {
            size_t complete = 0; // length of the complete messages to answer now
            size_t needed = 0;   // length of the next message, as far as it is known
            while (true) {
                size_t filled = end_ - begin_ - complete;
                needed = bench::HEADER_LEN;
                if (filled < bench::HEADER_LEN) {
                    break;
                }
                size_t body_len = 0;
                if (!bench::ParseHeader(&buffer_[begin_ + complete], body_len)) {
                    std::cerr << "broken header\n";
                    return; // closes the connection
                }
                needed += body_len;
                if (filled < needed) {
                    break;
                }
                complete += needed;
                if (!is_batch_) {
                    break;
                }
            }
            if (complete == 0) {
                Read(needed);
                return;
            }
            // Like ASock : send right now, and wait only for what the socket did not take.
            asio::error_code error;
            size_t sent = socket_.write_some(asio::buffer(&buffer_[begin_], complete), error);
            if (error && error != asio::error::would_block && error != asio::error::try_again) {
                return;
            }
            begin_ += sent;
            if (sent < complete) {
                SendRest(complete - sent);
                return;
            }
        }
    }

  private:
    void Read(size_t needed) {
        if (begin_ == end_) {
            begin_ = end_ = 0;
        }
        if (begin_ + needed > buffer_.size()) {
            memmove(buffer_.data(), buffer_.data() + begin_, end_ - begin_);
            end_ -= begin_;
            begin_ = 0;
            if (needed > buffer_.size()) {
                buffer_.resize(needed);
            }
        }
        auto self = shared_from_this();
        socket_.async_read_some(asio::buffer(buffer_.data() + end_, buffer_.size() - end_),
                                [this, self](const asio::error_code& error, size_t len) {
                                    if (!error) {
                                        end_ += len;
                                        Process();
                                    }
                                });
    }
    void SendRest(size_t len) {
        auto self = shared_from_this();
        asio::async_write(socket_, asio::buffer(&buffer_[begin_], len),
                          [this, self, len](const asio::error_code& error, size_t) {
                              if (!error) {
                                  begin_ += len;
                                  Process();
                              }
                          });
    }
    tcp::socket socket_;
    std::vector<char> buffer_;
    bool is_batch_;
    size_t begin_ = 0;
    size_t end_ = 0;
};

class Server {
  public:
    Server(asio::io_context& io, const tcp::endpoint& endpoint, size_t buffer, bool nodelay,
           bool is_batch)
        : acceptor_(io), buffer_(buffer), nodelay_(nodelay), is_batch_(is_batch) {
        acceptor_.open(endpoint.protocol());
#if !defined(_WIN32)
        acceptor_.set_option(tcp::acceptor::reuse_address(true));
#endif
        acceptor_.bind(endpoint);
        acceptor_.listen();
        Accept();
    }

  private:
    void Accept() {
        acceptor_.async_accept([this](const asio::error_code& error, tcp::socket socket) {
            if (error == asio::error::operation_aborted) {
                return;
            }
            if (error) {
                std::cerr << "accept: " << error.message() << "\n";
            } else {
                asio::error_code ignored;
                if (nodelay_) {
                    socket.set_option(tcp::no_delay(true), ignored);
                }
                std::make_shared<Session>(std::move(socket), buffer_, is_batch_)->Process();
            }
            Accept();
        });
    }
    tcp::acceptor acceptor_;
    size_t buffer_;
    bool nodelay_;
    bool is_batch_;
};

int main(int argc, char* argv[]) {
    bench::Args args(argc, argv);
    std::string host = args.Str("host", "127.0.0.1");
    unsigned short port = (unsigned short)args.Num("port", 19990);
    size_t buffer = args.Num("buffer", 0); // 0 : same as the default of ASock
    bool nodelay = args.Num("nodelay", 1) != 0;
    bool is_batch = args.Num("batch", 0) != 0;
    size_t threads = args.Num("threads", 0); // 0 : same as the default of ASock
    std::string cpus = args.Str("cpus", "");
    args.RejectUnknown();
    bench::PinProcess(cpus);

    if (buffer == 0) {
        buffer = bench::HEADER_LEN + 1400;
    }
    if (buffer < bench::HEADER_LEN) {
        buffer = bench::HEADER_LEN;
    }
#if !defined(__APPLE__)
    if (threads == 0) {
        threads = std::thread::hardware_concurrency();
#if defined(__linux__)
        cpu_set_t usable_cpus; // see PinProcess
        if (sched_getaffinity(0, sizeof(usable_cpus), &usable_cpus) == 0) {
            threads = CPU_COUNT(&usable_cpus);
        }
#endif
    }
#endif
    if (threads == 0) {
        threads = 1;
    }
    try {
        asio::io_context io((int)threads);
        Server server(io, tcp::endpoint(asio::ip::make_address(host), port), buffer, nodelay,
                      is_batch);
        std::vector<std::thread> workers;
        for (size_t i = 0; i < threads; i++) {
            workers.emplace_back([&io] { io.run(); });
        }
        bench::ServeCommands(is_batch ? "asio_batch" : "asio", threads);
        io.stop();
        for (auto& worker : workers) {
            worker.join();
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
