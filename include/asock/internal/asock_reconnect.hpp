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

#ifndef ASOCKRECONNECT_HPP
#define ASOCKRECONNECT_HPP

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <random>
#include <thread>
#include "asock_address.hpp"

namespace asock {
/// @cond INTERNAL
//-----------------------------------------------------------------------------
// How long a client waits before it connects again : twice as long after every try, up to a limit
// ("exponential backoff"). Used by the client thread only, except for the settings.
class ReconnectWait {
public :
    // returns false if a value is invalid
    bool SetRange(int min_wait_ms, int max_wait_ms) {
        if (min_wait_ms < 1 || max_wait_ms < min_wait_ms) {
            return false;
        }
        min_wait_ms_ = min_wait_ms;
        max_wait_ms_ = max_wait_ms;
        next_wait_ms_ = min_wait_ms;
        return true;
    }
    // false : SetRange() was not called, the client does not connect again
    bool IsUsed() const {
        return min_wait_ms_ > 0;
    }
    void Reset() {
        next_wait_ms_ = min_wait_ms_;
    }
    // A connection was lost that has existed for this time. If it was a short one, the server
    // probably closes every connection at once : then the waiting time stays long.
    void OnConnectionLost(std::chrono::steady_clock::duration connected_time) {
        if (connected_time >= std::chrono::milliseconds(next_wait_ms_)) {
            Reset();
        }
    }
    // The time for the next try. It varies, up to a quarter less : otherwise all clients of a
    // server that was restarted would come at the same moment.
    int TakeNextWaitMs() {
        const int wait_ms = next_wait_ms_;
        next_wait_ms_ = wait_ms > max_wait_ms_ / 2 ? max_wait_ms_ : wait_ms * 2;
        std::mt19937 random(static_cast<unsigned int>(
            std::chrono::steady_clock::now().time_since_epoch().count() ^
            static_cast<long long>(reinterpret_cast<uintptr_t>(this))));
        return wait_ms - std::uniform_int_distribution<int>(0, wait_ms / 4)(random);
    }
    // Waits before the next try.
    // returns false if is_stop_requested became true
    bool Wait(const std::atomic<bool>& is_stop_requested) {
        const std::chrono::steady_clock::time_point end =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(TakeNextWaitMs());
        while (!is_stop_requested) {
            const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
            if (now >= end) {
                return true;
            }
            const std::chrono::steady_clock::duration interval =
                std::chrono::milliseconds(STOP_CHECK_INTERVAL_MS);
            std::this_thread::sleep_for((std::min)(interval, end - now));
        }
        return false;
    }

private :
    int min_wait_ms_ {0};
    int max_wait_ms_ {0};
    int next_wait_ms_ {0};
};
/// @endcond
} //namespace asock
#endif
