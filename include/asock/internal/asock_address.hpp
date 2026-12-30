/******************************************************************************
MIT License

Copyright (c) 2026 jung hyun, ko

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
 *****************************************************************************/

#ifndef ASOCKADDRESS_HPP
#define ASOCKADDRESS_HPP

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include "asock_comm.hpp"

#if defined __APPLE__ || defined __linux__
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace asock {
/// @cond INTERNAL
const SOCKET_T NO_SOCKET = static_cast<SOCKET_T>(-1);
// A server may have several addresses. If one does not answer within this time, the next one is
// tried too, without giving up the first one (RFC 8305, "happy eyeballs"). Windows for example
// needs 2 seconds to find out that nobody listens on ::1, the first address of localhost.
const int NEXT_ADDRESS_DELAY_MS = 250;
// A client that is connecting finds out after this time (at most) that Disconnect() was called.
const int STOP_CHECK_INTERVAL_MS = 10;

//-----------------------------------------------------------------------------
// flags : see getaddrinfo(). returns 0 or its error.
inline int LookUpAddresses(const std::string& host, int flags, int port,
                           std::vector<SocketAddress>* addresses) {
    struct addrinfo hints;
    memset(&hints, 0x00, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM; // otherwise every address is reported several times
    hints.ai_flags    = flags;
    struct addrinfo* result = nullptr;
    const int error = getaddrinfo(host.c_str(), nullptr, &hints, &result);
    if (error != 0) {
        return error;
    }
    for (const struct addrinfo* info = result; info != nullptr; info = info->ai_next) {
        SocketAddress address;
        memset(&address, 0x00, sizeof(address));
        if (info->ai_family == AF_INET) {
            memcpy(&address.v4, info->ai_addr, sizeof(address.v4));
            address.v4.sin_port = htons(static_cast<unsigned short>(port));
        } else if (info->ai_family == AF_INET6) {
            memcpy(&address.v6, info->ai_addr, sizeof(address.v6));
            address.v6.sin6_port = htons(static_cast<unsigned short>(port));
        } else {
            continue;
        }
        addresses->push_back(address);
    }
    freeaddrinfo(result);
    return 0;
}

//-----------------------------------------------------------------------------
// ip : for example "192.168.0.5", "2001:db8::5" or "fe80::1%eth0". Nothing is looked up.
inline bool ParseIp(const std::string& ip, int port, SocketAddress* address) {
    std::vector<SocketAddress> addresses;
    if (ip.empty() || ip[0] == '[' || // windows would accept "[::1]"
        LookUpAddresses(ip, AI_NUMERICHOST, port, &addresses) != 0 || addresses.empty()) {
        return false;
    }
    if (ip.find('%') != std::string::npos && addresses[0].v6.sin6_scope_id == 0) {
        return false; // macOS : there is no such network interface
    }
    *address = addresses[0];
    return true;
}

//-----------------------------------------------------------------------------
// false : probably a mistake in an ip address, or a url. It must not be looked up.
inline bool IsHostName(const std::string& host) {
    return host.find_first_not_of("0123456789.") != std::string::npos &&
           host.find_first_of(":/[]% ") == std::string::npos;
}

//-----------------------------------------------------------------------------
// port may be nullptr. An IPv4 client of an IPv6 server : without the prefix "::ffff:"
// returns false if it is not an address of TCP or UDP
inline bool GetAddressText(const SocketAddress& address, std::string* ip, int* port) {
    const bool is_v6 = address.v4.sin_family == AF_INET6;
    if (!is_v6 && address.v4.sin_family != AF_INET) {
        return false;
    }
    char text[256];
    if (is_v6 && !IN6_IS_ADDR_V4MAPPED(&address.v6.sin6_addr)) {
        // unlike inet_ntop, it shows the network interface too : "fe80::1%eth0"
        if (getnameinfo(reinterpret_cast<const SOCKADDR*>(&address), address.GetLen(),
                        text, sizeof(text), nullptr, 0, NI_NUMERICHOST) != 0) {
            return false;
        }
    } else {
        struct in_addr v4 = address.v4.sin_addr;
        if (is_v6) {
            memcpy(&v4, reinterpret_cast<const char*>(&address.v6.sin6_addr) + 12, sizeof(v4));
        }
        if (inet_ntop(AF_INET, &v4, text, sizeof(text)) == nullptr) {
            return false;
        }
    }
    *ip = text;
    if (port != nullptr) {
        *port = ntohs(is_v6 ? address.v6.sin6_port : address.v4.sin_port);
    }
    return true;
}

//-----------------------------------------------------------------------------
// Finds the addresses of a server, the best one first.
// get_error_text : makes a text of an error of getaddrinfo().
// is_cancelled   : asked again and again while waiting, may be empty.
// returns false if there is none, if the time is over, or if it was cancelled
inline bool ResolveHost(const std::string& host, int port,
                        const std::chrono::steady_clock::time_point& deadline,
                        const std::function<std::string(int)>& get_error_text,
                        std::vector<SocketAddress>* addresses, std::string* err_msg,
                        const std::function<bool()>& is_cancelled = nullptr) {
    SocketAddress address;
    if (ParseIp(host, port, &address)) {
        addresses->push_back(address);
        return true;
    }
    if (!IsHostName(host)) {
        *err_msg = "invalid ip address or host name [" + host + "]";
        return false;
    }
    // getaddrinfo() can not be interrupted, it may take longer than the user wants to wait. Then
    // the thread goes on alone, so it uses nothing of the caller.
    struct Result {
        int error {0};
        std::vector<SocketAddress> addresses;
    };
    const std::shared_ptr<std::promise<Result>> promise = std::make_shared<std::promise<Result>>();
    std::future<Result> future = promise->get_future();
    try {
        std::thread([promise, host, port] {
            Result result;
#ifdef WIN32
            WSADATA wsa_data;
            result.error = WSAStartup(MAKEWORD(2, 2), &wsa_data);
            if (result.error == 0) {
                result.error = LookUpAddresses(host, 0, port, &result.addresses);
                WSACleanup();
            }
#else
            result.error = LookUpAddresses(host, 0, port, &result.addresses);
#endif
            promise->set_value(result);
        }).detach();
    } catch (const std::system_error& e) {
        *err_msg = "thread start error [" + std::string(e.what()) + "]";
        return false;
    }
    const std::chrono::milliseconds interval(STOP_CHECK_INTERVAL_MS);
    while (future.wait_until((std::min)(deadline, std::chrono::steady_clock::now() + interval)) !=
           std::future_status::ready) {
        if (std::chrono::steady_clock::now() >= deadline) {
            *err_msg = "connect timeout [looking up " + host + "]";
            return false;
        }
        if (is_cancelled && is_cancelled()) {
            *err_msg = "connect cancelled [looking up " + host + "]";
            return false;
        }
    }
    const Result result = future.get();
    if (result.error != 0 || result.addresses.empty()) {
        *err_msg = "host name error [" + host + " : " +
                   (result.error != 0 ? get_error_text(result.error) : "no address") + "]";
        return false;
    }
    *addresses = result.addresses;
    return true;
}

//-----------------------------------------------------------------------------
// Connects a TCP socket to the first address that answers.
class AddressConnector {
public :
    // The addresses that failed, and why (errno or WSAGetLastError()).
    std::vector<std::pair<SocketAddress, int>> errors;

    ~AddressConnector() {
        for (const Attempt& attempt : attempts_) {
            CloseSocket(attempt.sock);
        }
    }
    // prepare      : must make the socket non-blocking.
    // is_cancelled : asked again and again while waiting, may be empty.
    // returns NO_SOCKET if all addresses failed (see errors), if the time is over, or if it was
    // cancelled
    SOCKET_T Connect(const std::vector<SocketAddress>& addresses,
                     const std::chrono::steady_clock::time_point& deadline,
                     const std::function<bool(SOCKET_T)>& prepare,
                     const std::function<bool()>& is_cancelled = nullptr) {
        size_t next = 0;
        std::chrono::steady_clock::time_point next_start = std::chrono::steady_clock::now();
        while (!is_cancelled || !is_cancelled()) {
            if (next < addresses.size() &&
                (attempts_.empty() || std::chrono::steady_clock::now() >= next_start)) {
                next_start = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(NEXT_ADDRESS_DELAY_MS);
                Start(addresses[next++], prepare);
                continue;
            }
            if (attempts_.empty()) {
                return NO_SOCKET; // all of them failed
            }
            const bool is_last = next == addresses.size() || deadline <= next_start;
            const int ready_cnt = Wait(is_last ? deadline : next_start);
            if (ready_cnt == 0 && std::chrono::steady_clock::now() >= deadline) {
                return NO_SOCKET;
            }
            for (size_t i = 0; i < attempts_.size(); ) {
                const SOCKET_T sock = attempts_[i].sock;
                int error = 0;
                if (attempts_[i].events == 0) {
                    i++;
                    continue;
                }
                if (IsConnected(attempts_[i], &error)) {
                    attempts_.erase(attempts_.begin() + i);
                    return sock;
                }
                Fail(attempts_[i].address, sock, error);
                attempts_.erase(attempts_.begin() + i);
                next_start = std::chrono::steady_clock::now(); // do not wait for the next one
            }
        }
        return NO_SOCKET;
    }

private :
    struct Attempt {
        SocketAddress address;
        SOCKET_T      sock;
        short         events; // what poll() has reported
    };
    std::vector<Attempt> attempts_; // those that are not connected yet

    static int GetLastSocketError() {
#ifdef WIN32
        return WSAGetLastError();
#else
        return errno;
#endif
    }
    static void CloseSocket(SOCKET_T sock) {
#ifdef WIN32
        closesocket(sock);
#else
        close(sock);
#endif
    }
    void Fail(const SocketAddress& address, SOCKET_T sock, int error) {
        errors.push_back(std::make_pair(address, error));
        if (sock != NO_SOCKET) {
            CloseSocket(sock);
        }
    }
    void Start(const SocketAddress& address, const std::function<bool(SOCKET_T)>& prepare) {
        const SOCKET_T sock = socket(address.v4.sin_family, SOCK_STREAM, 0);
        if (sock == NO_SOCKET || !prepare(sock)) {
            Fail(address, sock, GetLastSocketError()); // for example : no IPv6 on this computer
            return;
        }
        if (connect(sock, reinterpret_cast<const SOCKADDR*>(&address), address.GetLen()) != 0) {
            const int error = GetLastSocketError();
#ifdef WIN32
            const bool is_waiting = error == WSAEWOULDBLOCK;
#else
            const bool is_waiting = error == EINPROGRESS;
#endif
            if (!is_waiting) {
                Fail(address, sock, error);
                return;
            }
        }
        const Attempt attempt = {address, sock, 0};
        attempts_.push_back(attempt); // poll() reports it too if it is connected already
    }
    // Waits until something has happened, but only for a short time : the caller tries again.
    // returns the number of sockets with a result
    int Wait(const std::chrono::steady_clock::time_point& until) {
        std::vector<struct pollfd> polls(attempts_.size());
        for (size_t i = 0; i < polls.size(); i++) {
            polls[i].fd      = attempts_[i].sock;
            polls[i].events  = POLLOUT;
            polls[i].revents = 0;
        }
        const long long wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  until - std::chrono::steady_clock::now()).count() + 1;
        const int timeout_ms = wait_ms < 0 ? 0 : wait_ms > STOP_CHECK_INTERVAL_MS ?
                               STOP_CHECK_INTERVAL_MS : static_cast<int>(wait_ms);
#ifdef WIN32
        const int ready_cnt = WSAPoll(polls.data(), static_cast<ULONG>(polls.size()), timeout_ms);
#else
        const int ready_cnt = poll(polls.data(), static_cast<nfds_t>(polls.size()), timeout_ms);
#endif
        for (size_t i = 0; i < polls.size(); i++) {
            attempts_[i].events = ready_cnt > 0 ? polls[i].revents : 0;
        }
        return ready_cnt > 0 ? ready_cnt : 0; // interrupted : the caller tries again
    }
    static bool IsConnected(const Attempt& attempt, int* error) {
        socklen_t len = sizeof(*error);
        if (getsockopt(attempt.sock, SOL_SOCKET, SO_ERROR,
                       reinterpret_cast<char*>(error), &len) != 0) {
            *error = GetLastSocketError();
            return false;
        }
        return *error == 0 && (attempt.events & POLLOUT) &&
               !(attempt.events & (POLLERR | POLLNVAL));
    }
};
/// @endcond
} //namespace asock
#endif
