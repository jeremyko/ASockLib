// Load generator. Every echo server is measured with this same program.
//
// Every connection keeps "inflight" requests on the way : when an answer arrives,
// the next request is sent. One request + its answer counts as 1.
#include "bench_common.hpp"
#include <asio.hpp>
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <thread>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

using asio::ip::tcp;
using asio::ip::udp;
using Clock = std::chrono::steady_clock;

//-----------------------------------------------------------------------------
// Latency in ns. 64 buckets for every power of 2 : the error is below 2%.
class Histogram {
  public:
    Histogram() : buckets_(64 * 60, 0) {}
    void Add(uint64_t value) {
        buckets_[Index(value)]++;
        count_++;
        if (value > max_) {
            max_ = value;
        }
    }
    void Merge(const Histogram& other) {
        for (size_t i = 0; i < buckets_.size(); i++) {
            buckets_[i] += other.buckets_[i];
        }
        count_ += other.count_;
        max_ = other.max_ > max_ ? other.max_ : max_;
    }
    uint64_t Percentile(double percent) const {
        uint64_t rank = (uint64_t)((double)count_ * percent / 100.0);
        uint64_t seen = 0;
        for (size_t i = 0; i < buckets_.size(); i++) {
            seen += buckets_[i];
            if (seen > rank) {
                uint64_t value = Value(i);
                return value < max_ ? value : max_;
            }
        }
        return max_;
    }
    uint64_t Max() const { return max_; }
    uint64_t Count() const { return count_; }

  private:
    static size_t Index(uint64_t value) {
        if (value < 64) {
            return (size_t)value;
        }
#if defined(_MSC_VER)
        unsigned long top_bit = 0;
        _BitScanReverse64(&top_bit, value);
#else
        unsigned long top_bit = 63UL - (unsigned long)__builtin_clzll(value);
#endif
        size_t shift = top_bit - 6;
        return (shift + 1) * 64 + (size_t)((value >> shift) - 64);
    }
    static uint64_t Value(size_t index) {
        if (index < 64) {
            return index;
        }
        size_t shift = index / 64 - 1;
        return ((uint64_t)(index % 64 + 64) << shift) + (((uint64_t)1 << shift) >> 1);
    }
    std::vector<uint64_t> buckets_;
    uint64_t count_ = 0;
    uint64_t max_ = 0;
};

//-----------------------------------------------------------------------------
struct Shared {
    size_t size = 0;
    size_t inflight = 0;
    std::atomic<bool> is_measuring{false};
    std::atomic<bool> is_draining{false}; // send nothing new, wait for the answers
    std::atomic<size_t> errors{0};
};

class Connection {
  public:
    Connection(asio::io_context& io, Shared& shared, Histogram& histogram)
        : socket_(io), shared_(shared), histogram_(histogram), read_buffer_(64 * 1024),
          message_len_(bench::HEADER_LEN + shared.size) {
        // The messages are prepared once. Only the number in the body changes.
        batch_ = write_buffer_len / message_len_;
        batch_ = batch_ < 1 ? 1 : batch_;
        batch_ = batch_ > shared.inflight ? shared.inflight : batch_;
        write_buffer_.assign(batch_ * message_len_, 'x');
        for (size_t i = 0; i < batch_; i++) {
            bench::WriteHeader(&write_buffer_[i * message_len_], shared.size);
        }
    }
    void Connect(const tcp::endpoint& endpoint) {
        socket_.connect(endpoint);
        socket_.set_option(tcp::no_delay(true));
    }
    void Start() {
        to_send_ = shared_.inflight;
        Send();
        Read();
    }
    uint64_t Measured() const { return measured_; }
    size_t Unanswered() const { return is_failed_ ? 0 : sent_times_.size(); }

  private:
    static const size_t write_buffer_len = 64 * 1024;

    void Fail(const std::string& what) {
        if (!is_failed_) {
            is_failed_ = true;
            if (shared_.errors++ < 5) {
                std::cerr << "connection failed: " << what << "\n";
            }
        }
        asio::error_code ignored;
        socket_.close(ignored);
    }
    void Send() {
        if (is_sending_ || to_send_ == 0) {
            return;
        }
        if (shared_.is_draining) {
            if (sent_times_.empty()) {
                // Everything was answered : close normally.
                asio::error_code ignored;
                socket_.shutdown(tcp::socket::shutdown_both, ignored);
                socket_.close(ignored);
                is_closed_ = true;
            }
            return;
        }
        size_t cnt = to_send_ < batch_ ? to_send_ : batch_;
        Clock::time_point now = Clock::now();
        for (size_t i = 0; i < cnt; i++) {
            memcpy(&write_buffer_[i * message_len_ + bench::HEADER_LEN], &next_number_,
                   sizeof(next_number_));
            next_number_++;
            sent_times_.push_back(now);
        }
        to_send_ -= cnt;
        is_sending_ = true;
        asio::async_write(socket_, asio::buffer(write_buffer_.data(), cnt * message_len_),
                          [this](const asio::error_code& error, size_t) {
                              is_sending_ = false;
                              if (error) {
                                  Fail("send: " + error.message());
                                  return;
                              }
                              Send();
                          });
    }
    void Read() {
        socket_.async_read_some(asio::buffer(read_buffer_),
                                [this](const asio::error_code& error, size_t len) {
                                    if (is_closed_) {
                                        return;
                                    }
                                    if (error) {
                                        Fail("recv: " + error.message());
                                        return;
                                    }
                                    if (!Consume(len)) {
                                        Fail("wrong answer");
                                        return;
                                    }
                                    Send();
                                    if (!is_closed_) {
                                        Read();
                                    }
                                });
    }
    // Checks the header and the number of every answer. The rest of the body is only counted.
    bool Consume(size_t len) {
        const size_t checked_len = bench::HEADER_LEN + sizeof(uint64_t);
        Clock::time_point now = Clock::now();
        bool is_measuring = shared_.is_measuring.load(std::memory_order_relaxed);
        size_t pos = 0;
        while (pos < len) {
            if (answer_pos_ < checked_len) {
                size_t cnt = checked_len - answer_pos_;
                cnt = cnt < len - pos ? cnt : len - pos;
                memcpy(answer_ + answer_pos_, &read_buffer_[pos], cnt);
                answer_pos_ += cnt;
                pos += cnt;
                if (answer_pos_ < checked_len) {
                    return true;
                }
                size_t body_len = 0;
                uint64_t number = 0;
                memcpy(&number, answer_ + bench::HEADER_LEN, sizeof(number));
                if (!bench::ParseHeader(answer_, body_len) || body_len != shared_.size ||
                    number != expected_number_ || sent_times_.empty()) {
                    return false;
                }
            }
            size_t cnt = message_len_ - answer_pos_;
            cnt = cnt < len - pos ? cnt : len - pos;
            answer_pos_ += cnt;
            pos += cnt;
            if (answer_pos_ == message_len_) {
                if (is_measuring) {
                    histogram_.Add((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       now - sent_times_.front()).count());
                    measured_++;
                }
                sent_times_.pop_front();
                expected_number_++;
                answer_pos_ = 0;
                to_send_++;
            }
        }
        return true;
    }

    tcp::socket socket_;
    Shared& shared_;
    Histogram& histogram_;
    std::vector<char> read_buffer_;
    std::vector<char> write_buffer_;
    size_t message_len_;
    size_t batch_ = 1;
    size_t to_send_ = 0;
    bool is_sending_ = false;
    bool is_failed_ = false;
    bool is_closed_ = false;
    std::deque<Clock::time_point> sent_times_;
    uint64_t next_number_ = 0;
    uint64_t expected_number_ = 0;
    char answer_[bench::HEADER_LEN + sizeof(uint64_t)];
    size_t answer_pos_ = 0;
    uint64_t measured_ = 0;
};

//-----------------------------------------------------------------------------
// --udp 1 : one socket. Datagrams can get lost, so every request in flight has its own slot : if
// one is lost, the others go on, and its slot is used again after a while.
class UdpConnection {
  public:
    UdpConnection(asio::io_context& io, Shared& shared, Histogram& histogram)
        : socket_(io), timer_(io), shared_(shared), histogram_(histogram),
          read_buffer_(bench::MAX_DATAGRAM_LEN), slots_(shared.inflight) {
        for (size_t i = 0; i < slots_.size(); i++) {
            slots_[i].number = i;
            slots_[i].message.assign(bench::HEADER_LEN + shared.size, 'x');
            bench::WriteHeader(slots_[i].message.data(), shared.size);
        }
    }
    void Connect(const udp::endpoint& endpoint) {
        socket_.connect(endpoint);
        socket_.non_blocking(true);
    }
    void Start() {
        waiting_ = slots_.size();
        for (Slot& slot : slots_) {
            slot.is_waiting = true;
            Send(slot, Clock::now());
        }
        Read();
        CheckLost();
    }
    uint64_t Measured() const { return measured_; }
    uint64_t Lost() const { return lost_; }

  private:
    struct Slot {
        std::string message;
        uint64_t number = 0; // number % count of slots : which slot it is
        Clock::time_point sent_time;
        bool is_waiting = false;
    };

    void Close() {
        is_closed_ = true;
        asio::error_code ignored;
        socket_.close(ignored);
        timer_.cancel();
    }
    void Fail(const std::string& what) {
        if (!is_closed_ && shared_.errors++ < 5) {
            std::cerr << "udp socket failed: " << what << "\n";
        }
        Close();
    }
    static bool IsWouldBlock(const asio::error_code& error) {
        return error == asio::error::would_block || error == asio::error::try_again;
    }
    // Uses the slot for the next request.
    void Send(Slot& slot, Clock::time_point now) {
        if (shared_.is_draining) {
            slot.is_waiting = false;
            if (--waiting_ == 0) {
                Close(); // everything was answered or is lost
            }
            return;
        }
        slot.number += slots_.size();
        memcpy(&slot.message[bench::HEADER_LEN], &slot.number, sizeof(slot.number));
        slot.sent_time = now;
        asio::error_code error;
        socket_.send(asio::buffer(slot.message), 0, error);
        if (IsWouldBlock(error)) {
            socket_.async_send(asio::buffer(slot.message),
                               [this](const asio::error_code& send_error, size_t) {
                                   if (send_error && !is_closed_) {
                                       Fail("send: " + send_error.message());
                                   }
                               });
        } else if (error) {
            Fail("send: " + error.message());
        }
    }
    void Read() {
        socket_.async_receive(asio::buffer(read_buffer_), [this](asio::error_code error,
                                                                 size_t len) {
            // Usually more answers are waiting.
            for (size_t i = 0; !error && i < slots_.size(); i++) {
                if (!Consume(len)) {
                    Fail("wrong answer");
                }
                if (is_closed_) {
                    return;
                }
                if (i + 1 < slots_.size()) {
                    len = socket_.receive(asio::buffer(read_buffer_), 0, error);
                }
            }
            if (is_closed_) {
                return;
            }
            if (error && !IsWouldBlock(error)) {
                Fail("recv: " + error.message());
                return;
            }
            Read();
        });
    }
    bool Consume(size_t len) {
        size_t body_len = 0;
        if (len != bench::HEADER_LEN + shared_.size ||
            !bench::ParseHeader(read_buffer_.data(), body_len) || body_len != shared_.size) {
            return false;
        }
        uint64_t number = 0;
        memcpy(&number, &read_buffer_[bench::HEADER_LEN], sizeof(number));
        Slot& slot = slots_[number % slots_.size()];
        if (!slot.is_waiting || slot.number != number) {
            return true; // too late, it was counted as lost
        }
        Clock::time_point now = Clock::now();
        if (shared_.is_measuring.load(std::memory_order_relaxed)) {
            histogram_.Add((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                               now - slot.sent_time).count());
            measured_++;
        }
        Send(slot, now);
        return true;
    }
    void CheckLost() {
        timer_.expires_after(std::chrono::milliseconds(100));
        timer_.async_wait([this](const asio::error_code& error) {
            if (error || is_closed_) {
                return;
            }
            Clock::time_point now = Clock::now();
            for (Slot& slot : slots_) {
                if (slot.is_waiting && now - slot.sent_time > std::chrono::milliseconds(500)) {
                    if (shared_.is_measuring) {
                        lost_++;
                    }
                    Send(slot, now);
                    if (is_closed_) {
                        return;
                    }
                }
            }
            CheckLost();
        });
    }

    udp::socket socket_;
    asio::steady_timer timer_;
    Shared& shared_;
    Histogram& histogram_;
    std::vector<char> read_buffer_;
    std::vector<Slot> slots_;
    size_t waiting_ = 0; // slots that wait for an answer
    bool is_closed_ = false;
    uint64_t measured_ = 0;
    uint64_t lost_ = 0;
};

struct Worker {
    asio::io_context io{1};
    Histogram histogram;
    std::vector<std::unique_ptr<Connection>> connections;
    std::vector<std::unique_ptr<UdpConnection>> udp_connections; // --udp 1 : instead of these
    std::thread thread;
    std::atomic<bool> is_done{false};
    Clock::duration busy{0}; // time spent on work while measuring

    // Never sleeps. A sleeping thread must be woken up by the kernel, and on Linux the
    // server pays for that within send() if both run on the same PC.
    void Spin(const Shared& shared) {
        Clock::time_point last = Clock::now();
        while (!io.stopped()) {
            size_t handled = io.poll_one();
            Clock::time_point now = Clock::now();
            if (handled > 0 && shared.is_measuring.load(std::memory_order_relaxed)) {
                busy += now - last;
            }
            last = now;
        }
    }
};

//-----------------------------------------------------------------------------
int main(int argc, char* argv[]) {
    bench::Args args(argc, argv);
    std::string host = args.Str("host", "127.0.0.1");
    unsigned short port = (unsigned short)args.Num("port", 19990);
    Shared shared;
    shared.size = args.Num("size", 64);
    shared.inflight = args.Num("inflight", 1);
    size_t conns = args.Num("conns", 100);
    size_t threads = args.Num("threads", 4);
    size_t warmup = args.Num("warmup", 5);
    size_t secs = args.Num("secs", 30);
    bool is_spin = args.Num("spin", 1) != 0;
    bool is_udp = args.Num("udp", 0) != 0;
    std::string cpus = args.Str("cpus", "");
    args.RejectUnknown();
    if (shared.size < sizeof(uint64_t) || shared.size > bench::MAX_BODY_LEN ||
        shared.inflight == 0 || conns == 0 || threads == 0 || secs == 0) {
        std::cerr << "--size must be 8 or more. --inflight, --conns, --threads, --secs must not be 0\n";
        return EXIT_FAILURE;
    }
    if (is_udp && shared.size > bench::MAX_DATAGRAM_LEN - bench::HEADER_LEN) {
        std::cerr << "--size is too large for UDP\n";
        return EXIT_FAILURE;
    }
    bench::PinProcess(cpus);
    threads = threads < conns ? threads : conns;

    std::vector<std::unique_ptr<Worker>> workers;
    try {
        tcp::endpoint endpoint(asio::ip::make_address(host), port);
        for (size_t i = 0; i < threads; i++) {
            workers.emplace_back(new Worker);
        }
        for (size_t i = 0; i < conns; i++) {
            Worker& worker = *workers[i % threads];
            if (is_udp) {
                worker.udp_connections.emplace_back(
                    new UdpConnection(worker.io, shared, worker.histogram));
                worker.udp_connections.back()->Connect(
                    udp::endpoint(asio::ip::make_address(host), port));
                continue;
            }
            worker.connections.emplace_back(new Connection(worker.io, shared, worker.histogram));
            worker.connections.back()->Connect(endpoint);
        }
    } catch (const std::exception& e) {
        std::cerr << "can not connect: " << e.what() << "\n";
        return EXIT_FAILURE;
    }
    for (auto& worker : workers) {
        Worker* ptr = worker.get();
        worker->thread = std::thread([ptr, is_spin, &shared] {
            for (auto& connection : ptr->connections) {
                connection->Start();
            }
            for (auto& connection : ptr->udp_connections) {
                connection->Start();
            }
            if (is_spin) {
                ptr->Spin(shared);
            } else {
                ptr->io.run();
            }
            ptr->is_done = true;
        });
    }

    std::this_thread::sleep_for(std::chrono::seconds(warmup));
    // The runner asks the server for its cpu time when it sees these two lines.
    std::cout << "MEASURE_START" << std::endl;
    uint64_t cpu_start = bench::ProcessCpuNs();
    Clock::time_point start = Clock::now();
    shared.is_measuring = true;
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    shared.is_measuring = false;
    double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    uint64_t cpu_used = bench::ProcessCpuNs() - cpu_start;
    std::cout << "MEASURE_END" << std::endl;

    // Every request must be answered, also the last ones.
    shared.is_draining = true;
    Clock::time_point drain_limit = Clock::now() + std::chrono::seconds(10);
    for (auto& worker : workers) {
        while (!worker->is_done && Clock::now() < drain_limit) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        worker->io.stop();
    }
    Histogram total;
    size_t idle = 0;
    size_t unanswered = 0;
    uint64_t lost = 0;
    double busy_secs = is_spin ? 0 : (double)cpu_used / 1e9;
    for (auto& worker : workers) {
        worker->thread.join();
        total.Merge(worker->histogram);
        busy_secs += std::chrono::duration<double>(worker->busy).count();
        for (auto& connection : worker->connections) {
            idle += connection->Measured() == 0 ? 1 : 0;
            unanswered += connection->Unanswered();
        }
        for (auto& connection : worker->udp_connections) {
            idle += connection->Measured() == 0 ? 1 : 0;
            lost += connection->Lost();
        }
    }

    if (unanswered > 0) {
        std::cerr << unanswered << " requests were never answered\n";
        shared.errors++;
    }

    double rps = (double)total.Count() / elapsed;
    char result[512];
    snprintf(result, sizeof(result),
             "RESULT {\"rps\": %.1f, \"mbps\": %.2f, \"p50_us\": %.1f, \"p99_us\": %.1f, "
             "\"p999_us\": %.1f, \"max_us\": %.1f, \"count\": %llu, \"elapsed\": %.3f, "
             "\"errors\": %llu, \"idle_conns\": %llu, \"lost\": %llu, \"loadgen_busy\": %.1f}",
             rps, rps * (double)shared.size / 1e6, (double)total.Percentile(50) / 1e3,
             (double)total.Percentile(99) / 1e3, (double)total.Percentile(99.9) / 1e3,
             (double)total.Max() / 1e3, (unsigned long long)total.Count(), elapsed,
             (unsigned long long)shared.errors.load(), (unsigned long long)idle,
             (unsigned long long)lost,
             // 100% : all threads of this program had work all the time
             busy_secs / elapsed / (double)threads * 100.0);
    std::cout << result << std::endl;
    return shared.errors == 0 && total.Count() > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
