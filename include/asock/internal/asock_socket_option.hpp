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

#ifndef ASOCKSOCKETOPTION_HPP
#define ASOCKSOCKETOPTION_HPP

#include <cstring>
#include <string>
#include <type_traits>
#include <vector>
#include "asock_comm.hpp"

namespace asock {
/// @cond INTERNAL
// The names of the keep alive options are not the same on every system.
#ifdef WIN32
const int KEEP_ALIVE_IDLE_OPTION     = 3;  // TCP_KEEPIDLE, old windows SDKs have no name for it
const int KEEP_ALIVE_INTERVAL_OPTION = 17; // TCP_KEEPINTVL
const int KEEP_ALIVE_COUNT_OPTION    = 16; // TCP_KEEPCNT
#else
#ifdef __APPLE__
const int KEEP_ALIVE_IDLE_OPTION     = TCP_KEEPALIVE;
#else
const int KEEP_ALIVE_IDLE_OPTION     = TCP_KEEPIDLE;
#endif
const int KEEP_ALIVE_INTERVAL_OPTION = TCP_KEEPINTVL;
const int KEEP_ALIVE_COUNT_OPTION    = TCP_KEEPCNT;
#endif

//-----------------------------------------------------------------------------
// The value of an option, as setsockopt() expects it.
template <typename T>
std::string ToOptionValue(const T& value) {
    static_assert(std::is_trivially_copyable<T>::value && !std::is_pointer<T>::value,
                  "an int or the struct that the system expects for this option");
    return std::string(reinterpret_cast<const char*>(&value), sizeof(value));
}
inline std::string ToOptionValue(bool value) {
    const int number = value ? 1 : 0; // one byte would be refused
    return ToOptionValue(number);
}

struct SocketOption {
    SocketOption(int option_level, int option_name, const std::string& option_value,
                 const std::string& option_text = "")
        : level(option_level), name(option_name), value(option_value), text(option_text) {
        if (text.empty()) {
            text = "level " + std::to_string(level) + ", name " + std::to_string(name);
        }
    }
    int         level;
    int         name;
    std::string value; // see ToOptionValue()
    std::string text;  // for error messages
};

//-----------------------------------------------------------------------------
// These set errno or WSAGetLastError() if they return false.
inline bool SetOption(SOCKET_T sock, const SocketOption& option) {
    return setsockopt(sock, option.level, option.name, option.value.data(),
                      static_cast<socklen_t>(option.value.length())) == 0;
}
template <typename T>
bool GetOption(SOCKET_T sock, int level, int name, T* value) {
    static_assert(std::is_trivially_copyable<T>::value && !std::is_pointer<T>::value,
                  "an int or the struct that the system uses for this option");
    T result;
    memset(&result, 0x00, sizeof(result)); // windows fills only one byte for some options
    socklen_t len = sizeof(result);
    if (getsockopt(sock, level, name, reinterpret_cast<char*>(&result), &len) != 0) {
        return false;
    }
    memcpy(value, &result, sizeof(result));
    return true;
}
inline bool GetOption(SOCKET_T sock, int level, int name, bool* value) {
    int number = 0;
    if (!GetOption(sock, level, name, &number)) {
        return false;
    }
    *value = number != 0; // macOS : not always 1
    return true;
}

/// @endcond
//-----------------------------------------------------------------------------
/// The functions to set the options of the sockets, for all servers and clients.
/// Without them, the system decides, except that asock turns SO_KEEPALIVE on for the connections
/// of a server, and that it enlarges the buffers of UDP sockets if a datagram would not fit.
///  - Call them before running the server / connecting the client. They apply to every connection
///    from then on, also if you run the server or connect again.
///  - A client may call them while it is connected too : its connection is changed at once.
///  - A running server : see SetSocketOptionById().
///
/// If the system refuses an option, running the server / connecting fails, and GetLastErrMsg()
/// tells which one it is.
class ASockOptionBase {
public :
    /// @cond INTERNAL
    virtual ~ASockOptionBase() {}
    /// @endcond
    //-------------------------------------------------------------------------
    /// TCP, TLS, WebSocket only. Sends small packets at once (TCP_NODELAY).
    /// By default, the system may keep a small packet until the peer has confirmed the former one.
    /// This saves network traffic, but it can take some 10 milliseconds or more. It concerns you
    /// if you send several small packets one after another without waiting for an answer.
    /// @param is_use  true : send at once
    /// @return false if the client is connected and the system refuses it, or if the server is
    ///         running
    bool SetTcpNoDelay(bool is_use) {
        return ChangeSocketOptions({
            SocketOption(IPPROTO_TCP, TCP_NODELAY, ToOptionValue(is_use), "TCP_NODELAY")});
    }
    //-------------------------------------------------------------------------
    /// TCP, TLS, WebSocket only. Finds out that the peer does not exist any more, for example
    /// because its computer was turned off or the network was interrupted (SO_KEEPALIVE).
    /// If nothing was received for idle_secs, the system asks the peer every interval_secs. After
    /// probe_cnt questions without an answer, the connection is closed and the disconnected
    /// callback is invoked. Example : (30, 5, 3) needs 45 seconds.
    /// By default, servers use the values of the system (usually 2 hours), and clients never ask.
    /// While data that was sent is not confirmed yet, the system does not ask : it sends the data
    /// again and gives up after its own time limit, which can be several minutes.
    /// Windows : needs windows 10 version 1709 or later.
    /// @param idle_secs      at least 1
    /// @param interval_secs  at least 1
    /// @param probe_cnt      at least 1
    /// @return false if a value is invalid, if the client is connected and the system refuses
    ///         it, or if the server is running
    bool SetKeepAlive(int idle_secs, int interval_secs, int probe_cnt) {
        if (idle_secs < 1 || interval_secs < 1 || probe_cnt < 1) {
            SetOptionErrMsg("keep alive value is invalid");
            return false;
        }
        return ChangeSocketOptions({
            SocketOption(SOL_SOCKET, SO_KEEPALIVE, ToOptionValue(true), "SO_KEEPALIVE"),
            SocketOption(IPPROTO_TCP, KEEP_ALIVE_IDLE_OPTION, ToOptionValue(idle_secs),
                         "keep alive idle time"),
            SocketOption(IPPROTO_TCP, KEEP_ALIVE_INTERVAL_OPTION, ToOptionValue(interval_secs),
                         "keep alive interval"),
            SocketOption(IPPROTO_TCP, KEEP_ALIVE_COUNT_OPTION, ToOptionValue(probe_cnt),
                         "keep alive count")});
    }
    //-------------------------------------------------------------------------
    /// The size of the buffers that the system has for each socket (SO_SNDBUF, SO_RCVBUF).
    /// Usually this is not necessary : the system changes the size of TCP buffers as needed, and
    /// it may stop doing that if you set them. Measure if it helps.
    /// It is not related to the receive buffer of asock, and not to SetMaxPendingSendSize().
    /// The system may use another size : Linux doubles the value, and it has an upper limit
    /// (net.core.wmem_max, net.core.rmem_max). GetSocketOption() of a client and
    /// GetSocketOptionById() of a server tell the size that is used.
    /// UDP : a datagram that is larger than the buffers can be lost.
    /// @param send_size  bytes. 0 : do not change it
    /// @param recv_size  bytes. 0 : do not change it
    /// @return false if a value is negative, if the client is connected and the system refuses
    ///         it, or if the server is running
    bool SetSocketBufferSize(int send_size, int recv_size) {
        if (send_size < 0 || recv_size < 0) {
            SetOptionErrMsg("socket buffer size is invalid");
            return false;
        }
        std::vector<SocketOption> options;
        if (send_size > 0) {
            options.push_back(
                SocketOption(SOL_SOCKET, SO_SNDBUF, ToOptionValue(send_size), "SO_SNDBUF"));
        }
        if (recv_size > 0) {
            options.push_back(
                SocketOption(SOL_SOCKET, SO_RCVBUF, ToOptionValue(recv_size), "SO_RCVBUF"));
        }
        return ChangeSocketOptions(options);
    }
    //-------------------------------------------------------------------------
    /// Any other option. See the documentation of setsockopt() of your system.
    /// Servers : it is set on the socket that waits for clients, before bind(). The connections
    /// take it over from there.
    /// Example : SetSocketOption(IPPROTO_IP, IP_TOS, 0x10)
    /// @param level  for example SOL_SOCKET or IPPROTO_TCP
    /// @param name   for example SO_RCVBUF
    /// @param value  usually an int or a bool, for some options a struct, for example linger
    /// @return false if the client is connected and the system refuses it, or if the server is
    ///         running
    template <typename T>
    bool SetSocketOption(int level, int name, const T& value) {
        return ChangeSocketOptions({SocketOption(level, name, ToOptionValue(value))});
    }

protected :
    /// @cond INTERNAL
    // All of them are for every socket that is created from now on.
    std::vector<SocketOption> socket_options_;

    virtual void SetOptionErrMsg(const std::string& err_msg) = 0;
    // Adds them to socket_options_. A connected client : sets them on its socket before.
    // returns false if this is not possible, the error message is set.
    virtual bool ChangeSocketOptions(const std::vector<SocketOption>& options) = 0;

    void KeepSocketOptions(const std::vector<SocketOption>& options) {
        for (const SocketOption& option : options) {
            bool is_replaced = false;
            for (SocketOption& old_option : socket_options_) {
                if (old_option.level == option.level && old_option.name == option.name) {
                    old_option = option;
                    is_replaced = true;
                }
            }
            if (!is_replaced) {
                socket_options_.push_back(option);
            }
        }
    }
    /// @endcond
};
} //namespace asock
#endif
