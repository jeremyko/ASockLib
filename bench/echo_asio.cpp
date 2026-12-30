// Echo server made with standalone Asio.
// It does the same work as echo_asock : reads as much as fits in the buffer,
// splits it into messages by the 4 byte header, and answers every message
// with its own send.
// The threads are used like in ASock : every thread has its own io_context and handles its own
// connections. On Windows, all threads share one io_context (one completion port).
// --batch 1 : answers all messages in the buffer with one send.
// --udp 1 : see UdpServer.
#include "bench_common.hpp"
#include <asio.hpp>
#include <memory>
#include <thread>

using asio::ip::tcp;
using asio::ip::udp;
// Avoids the indirect calls of tcp::socket, which works with any executor.
using Socket = asio::basic_stream_socket<tcp, asio::io_context::executor_type>;
using UdpSocket = asio::basic_datagram_socket<udp, asio::io_context::executor_type>;
using IoContexts = std::vector<std::unique_ptr<asio::io_context>>;

class Session : public std::enable_shared_from_this<Session> {
  public:
    Session(Socket socket, size_t buffer, bool is_batch)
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
    Socket socket_;
    std::vector<char> buffer_;
    bool is_batch_;
    size_t begin_ = 0;
    size_t end_ = 0;
};

class Server {
  public:
    Server(IoContexts& ios, const tcp::endpoint& endpoint, size_t buffer, bool nodelay,
           bool is_batch)
        : ios_(ios), acceptor_(*ios[0]), buffer_(buffer), nodelay_(nodelay), is_batch_(is_batch) {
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
        asio::io_context& io = *ios_[next_io_++ % ios_.size()];
        acceptor_.async_accept(io, [this](const asio::error_code& error, Socket socket) {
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
    IoContexts& ios_;
    size_t next_io_ = 0;
    tcp::acceptor acceptor_;
    size_t buffer_;
    bool nodelay_;
    bool is_batch_;
};

// The fastest way that Asio has : after it was woken up, it receives and answers until nothing is
// left, without going back to the io_context. Nothing is copied : the answer is sent from the
// receive buffer.
class UdpServer {
  public:
    UdpServer(asio::io_context& io, const udp::endpoint& endpoint, size_t buffer)
        : socket_(io, endpoint), buffer_(buffer) {
        socket_.set_option(asio::socket_base::receive_buffer_size(bench::UDP_RECV_BUFFER_LEN));
        socket_.non_blocking(true);
        Receive();
    }

  private:
    // Afterwards the io_context gets a chance to stop.
    static const size_t max_datagrams = 1024;

    // Both ways were measured : each one is the fastest on its systems.
    void Receive() {
#if defined(_WIN32)
        socket_.async_receive_from(asio::buffer(buffer_), client_,
                                   [this](asio::error_code error, size_t len) {
                                       if (error != asio::error::operation_aborted) {
                                           Process(error, len);
                                       }
                                   });
#else
        // async_receive_from() would try to receive first, but nothing is left.
        socket_.async_wait(udp::socket::wait_read, [this](asio::error_code error) {
            if (error != asio::error::operation_aborted) {
                size_t len = socket_.receive_from(asio::buffer(buffer_), client_, 0, error);
                Process(error, len);
            }
        });
#endif
    }
    void Process(asio::error_code error, size_t len) {
        for (size_t handled = 1;; handled++) {
            // Other errors concern one datagram only, for example if the client is gone (Windows).
            if (error == asio::error::would_block || error == asio::error::try_again) {
                break;
            }
            size_t body_len = 0;
            if (!error && len >= bench::HEADER_LEN &&
                bench::ParseHeader(buffer_.data(), body_len) &&
                body_len == len - bench::HEADER_LEN) {
                socket_.send_to(asio::buffer(buffer_.data(), len), client_, 0, error);
                if (error == asio::error::would_block || error == asio::error::try_again) {
                    SendLater(len);
                    return;
                }
            }
            if (handled == max_datagrams) {
                break;
            }
            len = socket_.receive_from(asio::buffer(buffer_), client_, 0, error);
        }
        Receive();
    }
    void SendLater(size_t len) {
        socket_.async_send_to(asio::buffer(buffer_.data(), len), client_,
                              [this](const asio::error_code& error, size_t) {
                                  if (error != asio::error::operation_aborted) {
                                      Receive();
                                  }
                              });
    }
    UdpSocket socket_;
    std::vector<char> buffer_;
    udp::endpoint client_;
};

int RunUdp(const std::string& host, unsigned short port, size_t buffer) {
    try {
        asio::io_context io(1); // one thread does everything
        UdpServer server(io, udp::endpoint(asio::ip::make_address(host), port),
                         buffer == 0 ? bench::MAX_DATAGRAM_LEN : buffer);
        std::thread worker([&io] { io.run(); });
        bench::ServeCommands("asio udp", 1);
        io.stop();
        worker.join();
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

int main(int argc, char* argv[]) {
    bench::Args args(argc, argv);
    std::string host = args.Str("host", "127.0.0.1");
    unsigned short port = (unsigned short)args.Num("port", 19990);
    size_t buffer = args.Num("buffer", 0); // 0 : same as the default of ASock
    bool nodelay = args.Num("nodelay", 1) != 0;
    bool is_batch = args.Num("batch", 0) != 0;
    size_t threads = args.Num("threads", 0); // 0 : same as the default of ASock
    bool is_udp = args.Num("udp", 0) != 0;   // always one thread
    std::string cpus = args.Str("cpus", "");
    args.RejectUnknown();
    bench::PinProcess(cpus);
    if (is_udp) {
        return RunUdp(host, port, buffer);
    }

    if (buffer == 0) {
        buffer = bench::HEADER_LEN + 1400;
    }
    if (buffer < bench::HEADER_LEN) {
        buffer = bench::HEADER_LEN;
    }
    if (threads == 0) {
        threads = std::thread::hardware_concurrency();
#if defined(__linux__)
        cpu_set_t usable_cpus; // see PinProcess
        if (sched_getaffinity(0, sizeof(usable_cpus), &usable_cpus) == 0) {
            threads = CPU_COUNT(&usable_cpus);
        }
#endif
    }
    if (threads == 0) {
        threads = 1;
    }
    try {
#if defined(_WIN32)
        const size_t io_cnt = 1;
#else
        const size_t io_cnt = threads;
#endif
        IoContexts ios;
        // Without them, run() returns if there is no connection.
        std::vector<asio::executor_work_guard<asio::io_context::executor_type>> guards;
        for (size_t i = 0; i < io_cnt; i++) {
            ios.emplace_back(new asio::io_context((int)(threads / io_cnt)));
            guards.push_back(asio::make_work_guard(*ios.back()));
        }
        Server server(ios, tcp::endpoint(asio::ip::make_address(host), port), buffer, nodelay,
                      is_batch);
        std::vector<std::thread> workers;
        for (size_t i = 0; i < threads; i++) {
            workers.emplace_back([&ios, i] { ios[i % ios.size()]->run(); });
        }
        bench::ServeCommands(is_batch ? "asio_batch" : "asio", threads);
        for (auto& io : ios) {
            io->stop();
        }
        for (auto& worker : workers) {
            worker.join();
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
