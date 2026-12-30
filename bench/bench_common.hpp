#ifndef ASOCK_BENCH_COMMON_HPP
#define ASOCK_BENCH_COMMON_HPP

// Things shared by the echo servers and the load generator.
// This file must not depend on ASock or Asio.

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#if defined(__linux__)
#include <sched.h>
#endif
#endif

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace bench {

// Same wire format as ASock : the body length as 4 bytes, most significant byte first.
const size_t HEADER_LEN = 4;
const size_t MAX_BODY_LEN = 64 * 1024 * 1024;
const size_t MAX_DATAGRAM_LEN = 65507; // UDP over IPv4, with the header

// SO_RCVBUF of the UDP servers. The default is too small for many requests at once, and then
// the benchmark would only measure how many datagrams are lost. Linux : see net.core.rmem_max.
const int UDP_RECV_BUFFER_LEN = 1024 * 1024;

inline void WriteHeader(char* dest, size_t body_len) {
    for (size_t i = 0; i < HEADER_LEN; i++) {
        dest[i] = (char)((body_len >> (8 * (HEADER_LEN - 1 - i))) & 0xFF);
    }
}

// returns false if the header is broken
inline bool ParseHeader(const char* src, size_t& body_len) {
    body_len = 0;
    for (size_t i = 0; i < HEADER_LEN; i++) {
        body_len = (body_len << 8) | (unsigned char)src[i];
    }
    return body_len <= MAX_BODY_LEN;
}

//-----------------------------------------------------------------------------
// "--name value" pairs only
class Args {
  public:
    Args(int argc, char* argv[]) {
        for (int i = 1; i < argc; i += 2) {
            std::string key = argv[i];
            if (key.compare(0, 2, "--") != 0 || i + 1 >= argc) {
                std::cerr << "usage: --name value ... (bad argument: " << key << ")\n";
                exit(EXIT_FAILURE);
            }
            values_[key.substr(2)] = argv[i + 1];
        }
    }
    std::string Str(const std::string& key, const std::string& default_val) {
        auto it = values_.find(key);
        if (it == values_.end()) {
            return default_val;
        }
        std::string found = it->second;
        values_.erase(it);
        return found;
    }
    size_t Num(const std::string& key, size_t default_val) {
        std::string text = Str(key, std::to_string(default_val));
        char* end = nullptr;
        unsigned long long value = strtoull(text.c_str(), &end, 10);
        if (text.empty() || text[0] == '-' || *end != '\0') {
            std::cerr << "--" << key << " needs a number: " << text << "\n";
            exit(EXIT_FAILURE);
        }
        return (size_t)value;
    }
    // call after every option was read
    void RejectUnknown() {
        if (!values_.empty()) {
            std::cerr << "unknown option: --" << values_.begin()->first << "\n";
            exit(EXIT_FAILURE);
        }
    }
  private:
    std::map<std::string, std::string> values_;
};

//-----------------------------------------------------------------------------
// cpus : "0-3" or "0,2,4". empty = no restriction.
inline void PinProcess(const std::string& cpus) {
    if (cpus.empty()) {
        return;
    }
    std::vector<int> list;
    std::stringstream stream(cpus);
    std::string part;
    while (std::getline(stream, part, ',')) {
        int first = 0;
        int last = 0;
        int cnt = sscanf(part.c_str(), "%d-%d", &first, &last);
        if (cnt < 1) {
            std::cerr << "bad --cpus: " << cpus << "\n";
            exit(EXIT_FAILURE);
        }
        if (cnt == 1) {
            last = first;
        }
        for (int cpu = first; cpu <= last; cpu++) {
            list.push_back(cpu);
        }
    }
    bool is_ok = !list.empty();
#if defined(_WIN32)
    DWORD_PTR mask = 0;
    for (int cpu : list) {
        if (cpu < 0 || cpu >= (int)(sizeof(mask) * 8)) {
            is_ok = false;
        } else {
            mask |= (DWORD_PTR)1 << cpu;
        }
    }
    is_ok = is_ok && SetProcessAffinityMask(GetCurrentProcess(), mask);
#elif defined(__linux__)
    cpu_set_t cpu_set;
    CPU_ZERO(&cpu_set);
    for (int cpu : list) {
        if (cpu < 0 || cpu >= CPU_SETSIZE) {
            is_ok = false;
        } else {
            CPU_SET((size_t)cpu, &cpu_set);
        }
    }
    is_ok = is_ok && sched_setaffinity(0, sizeof(cpu_set), &cpu_set) == 0;
#else
    std::cerr << "--cpus is not supported on this OS\n";
    is_ok = false;
#endif
    if (!is_ok) {
        std::cerr << "can not use cpus: " << cpus << "\n";
        exit(EXIT_FAILURE);
    }
}

//-----------------------------------------------------------------------------
// user + kernel time used by this process so far
inline uint64_t ProcessCpuNs() {
#if defined(_WIN32)
    FILETIME created, exited, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    uint64_t kernel_ticks = ((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
    uint64_t user_ticks = ((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime;
    return (kernel_ticks + user_ticks) * 100;
#else
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    return ((uint64_t)usage.ru_utime.tv_sec + (uint64_t)usage.ru_stime.tv_sec) * 1000000000ULL +
           ((uint64_t)usage.ru_utime.tv_usec + (uint64_t)usage.ru_stime.tv_usec) * 1000ULL;
#endif
}

inline uint64_t ProcessPeakMemory() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters;
    memset(&counters, 0x00, sizeof(counters));
    K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters));
    return counters.PeakWorkingSetSize;
#elif defined(__linux__)
    // ru_maxrss is not used : it also contains the memory of the runner that started us.
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.compare(0, 6, "VmHWM:") == 0) {
            return strtoull(line.c_str() + 6, nullptr, 10) * 1024;
        }
    }
    return 0;
#else
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    return (uint64_t)usage.ru_maxrss; // macOS : bytes
#endif
}

//-----------------------------------------------------------------------------
// Runs until "quit" or the end of stdin. "stat" prints the resources used so far.
inline void ServeCommands(const std::string& name, size_t threads) {
    std::cout << "READY " << name << " threads=" << threads << std::endl;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line == "stat") {
            std::cout << "STAT " << ProcessCpuNs() << " " << ProcessPeakMemory() << std::endl;
        } else if (line == "quit") {
            break;
        }
    }
}

} // namespace bench
#endif
