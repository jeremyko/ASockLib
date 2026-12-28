/****************************************************************************
 Copyright (c) 2025, ko jung hyun

 Permission is hereby granted, free of charge, to any person obtaining a copy
 of this software and associated documentation files (the "Software"), to deal
 in the Software without restriction, including without limitation the rights
 to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 copies of the Software, and to permit persons to whom the Software is
 furnished to do so, subject to the following conditions:

 The above copyright notice and this permission notice shall be included in
 all copies or substantial portions of the Software.

 THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 SOFTWARE.
 *****************************************************************************/

// NO THREAD SAFETY HERE !!! 

#ifndef CUMBUFFER_HPP
#define CUMBUFFER_HPP

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#ifdef CUMBUFFER_DEBUG
#include <iostream>
#endif

namespace cumbuffer {
// The size of a buffer if Init() is called without an argument.
static const size_t DEFAULT_BUFFER_LEN = 1024 * 4;
// Result of the functions of CumBuffer. If it is not OP_RSLT_OK, see GetErrMsg().
enum OP_RESULT {
    OP_RSLT_OK = 0,
    OP_RSLT_NO_DATA, // the buffer is empty
    OP_RSLT_BUFFER_FULL, // not enough free space, nothing was stored
    OP_RSLT_ALLOC_FAILED,
    OP_RSLT_INVALID_LEN, // more than the capacity, or more than what is stored
    OP_RSLT_INVALID_USAGE // not initialized, or a pointer is null
};
}

// Ring buffer for received data. Bytes are appended at the end and read from the front.
// Received data arrives in arbitrary pieces : they are collected here until a packet is complete.
// There are two ways to store data :
//  - Append() copies it.
//  - Without copying, for example with recv : write at most GetLinearFreeSpace() bytes to
//    GetLinearAppendPtr(), then call IncreaseData() with the length that was written.
// Init() or InitAutoGrowing() must be called before use.
// Not thread safe.
class CumBuffer {
public:
    CumBuffer() = default;
    virtual ~CumBuffer() = default;

    CumBuffer(const CumBuffer&) = delete;
    CumBuffer& operator=(const CumBuffer&) = delete;
    // A moved-from buffer becomes uninitialized (same as default constructed).
    CumBuffer(CumBuffer&& other) noexcept { MoveFrom(other); }
    CumBuffer& operator=(CumBuffer&& other) noexcept {
        if (this != &other) {
            MoveFrom(other);
        }
        return *this;
    }

    //-------------------------------------------------------------------------
    // Allocates the buffer, Append() does not enlarge it. Data that is already stored is lost.
    cumbuffer::OP_RESULT Init(size_t max_buffer_len = cumbuffer::DEFAULT_BUFFER_LEN) {
        return Initialize(max_buffer_len, false);
    }

    //-------------------------------------------------------------------------
    // If the buffer space runs out, it automatically doubles in size.
    // (repeatedly, until the appended data fits)
    cumbuffer::OP_RESULT InitAutoGrowing(size_t default_len = cumbuffer::DEFAULT_BUFFER_LEN) {
        return Initialize(default_len, true);
    }

    //-------------------------------------------------------------------------
    // Copies len bytes of data to the end : everything or nothing.
    // data may point into this buffer.
    cumbuffer::OP_RESULT Append(size_t len, char* data) {
        if (len > buffer_len_ && !is_infinite_buffer_) {
            err_msg_ = "invalid length";
            return cumbuffer::OP_RSLT_INVALID_LEN;
        }
        if (len == 0) {
            return cumbuffer::OP_RSLT_OK;
        }
        if (!IsInitialized() || data == nullptr) {
            err_msg_ = "invalid buffer or data";
            return cumbuffer::OP_RSLT_INVALID_USAGE;
        }

        std::vector<char> aliased_input;
        const std::uintptr_t source_address =
            reinterpret_cast<std::uintptr_t>(data);
        const std::uintptr_t storage_address =
            reinterpret_cast<std::uintptr_t>(storage_.data());
        const std::uintptr_t storage_end = storage_address + storage_.size();
        if (source_address >= storage_address && source_address < storage_end) {
            try {
                aliased_input.assign(data, data + len);
            } catch (const std::bad_alloc&) {
                err_msg_ = "alloc failed";
                return cumbuffer::OP_RSLT_ALLOC_FAILED;
            } catch (const std::length_error&) {
                err_msg_ = "alloc failed";
                return cumbuffer::OP_RSLT_ALLOC_FAILED;
            }
            data = aliased_input.data();
        }

        if (cumulated_len_ == buffer_len_) {
            if (!is_infinite_buffer_) {
                err_msg_ = "buffer full";
                return cumbuffer::OP_RSLT_BUFFER_FULL;
            }
            return GrowAndAppend(data, len, true);
        }

        if (cur_write_ < cur_read_) {
            const size_t gap = static_cast<size_t>(cur_read_ - cur_write_);
            if (gap >= len) {
                std::memmove(storage_.data() + cur_write_, data, len);
                cur_write_ += len;
                cumulated_len_ += len;
                return cumbuffer::OP_RSLT_OK;
            }
            if (is_infinite_buffer_) {
                return GrowAndAppend(data, len, true);
            }
            err_msg_ = "buffer full";
            return cumbuffer::OP_RSLT_BUFFER_FULL;
        }

        const size_t tail = buffer_len_ - static_cast<size_t>(cur_write_);
        if (len <= tail) {
            std::memmove(storage_.data() + cur_write_, data, len);
            cur_write_ += len;
            cumulated_len_ += len;
            return cumbuffer::OP_RSLT_OK;
        }

        const size_t second_block = len - tail;
        if (cur_write_ > 0 && second_block <= cur_read_) {
            if (tail > 0) {
                std::memmove(storage_.data() + cur_write_, data, tail);
            }
            std::memmove(storage_.data(), data + tail, second_block);
            cur_write_ = second_block;
            cumulated_len_ += len;
            return cumbuffer::OP_RSLT_OK;
        }

        if (is_infinite_buffer_) {
            return GrowAndAppend(data, len, false);
        }
        err_msg_ = "buffer full";
        return cumbuffer::OP_RSLT_BUFFER_FULL;
    }

    //-------------------------------------------------------------------------
    // Copies the first len bytes to out. They remain in the buffer.
    cumbuffer::OP_RESULT PeekData(size_t len, char* out) {
        const cumbuffer::OP_RESULT valid = ValidateBuffer(len);
        if (valid != cumbuffer::OP_RSLT_OK) {
            return valid;
        }
        if (out == nullptr) {
            err_msg_ = "invalid output buffer";
            return cumbuffer::OP_RSLT_INVALID_USAGE;
        }

        const size_t read = static_cast<size_t>(cur_read_);
        const size_t first = (len < buffer_len_ - read) ? len : buffer_len_ - read;
        if (first) {
            std::memcpy(out, storage_.data() + read, first);
        }
        if (len > first) {
            std::memcpy(out + first, storage_.data(), len - first);
        }
        return cumbuffer::OP_RSLT_OK;
    }

    //-------------------------------------------------------------------------
    //버퍼내 cur_read_ 만 이동.
    // Removes the first len bytes without copying them.
    cumbuffer::OP_RESULT ConsumeData(size_t len) {
        const cumbuffer::OP_RESULT valid = ValidateBuffer(len);
        if (valid != cumbuffer::OP_RSLT_OK) {
            return valid;
        }
        cur_read_ += len;
        if (cur_read_ > buffer_len_) {
            cur_read_ -= buffer_len_;
        }
        cumulated_len_ -= len;
        return cumbuffer::OP_RSLT_OK;
    }

    //-------------------------------------------------------------------------
    // Copies the first len bytes to out and removes them.
    cumbuffer::OP_RESULT GetData(size_t len, char* out) {
        const cumbuffer::OP_RESULT valid = ValidateBuffer(len);
        if (valid != cumbuffer::OP_RSLT_OK) {
            return valid;
        }
        const cumbuffer::OP_RESULT copied = PeekData(len, out);
        if (copied == cumbuffer::OP_RSLT_OK) {
            ConsumeData(len);
        }
        return copied;
    }

    //-------------------------------------------------------------------------
    // Are at least len bytes stored?
    cumbuffer::OP_RESULT ValidateBuffer(size_t len) {
        if (cumulated_len_ == 0) {
            err_msg_ = "no data";
            return cumbuffer::OP_RSLT_NO_DATA;
        }
        if (cumulated_len_ < len) {
            err_msg_ = "invalid length";
            return cumbuffer::OP_RSLT_INVALID_LEN;
        }
        return cumbuffer::OP_RSLT_OK;
    }

    //-------------------------------------------------------------------------
    size_t GetCumulatedLen() const { return cumulated_len_; } // length of the unread data
    size_t GetCapacity() const { return buffer_len_; } // size of the buffer
    // May consist of two parts, see GetLinearFreeSpace().
    size_t GetTotalFreeSpace() const { return buffer_len_ - cumulated_len_; }
    // Positions in the buffer, for tests and debugging.
    uint64_t GetCurReadPos() const { return cur_read_; }
    uint64_t GetCurWritePos() const { return cur_write_; }

    //-------------------------------------------------------------------------
    // Start of the unread data. It may wrap around the end : use GetContiguousData() to be sure.
    // nullptr if not initialized.
    char* GetUnReadDataPtr() {
        if (!IsInitialized()) {
            return nullptr;
        }
        if (cur_read_ == buffer_len_ && cumulated_len_ != 0) {
            //cur_read_ is at last position -> unread data starts at 0
            return storage_.data();
        }
        return storage_.data() + cur_read_;
    }

    //-------------------------------------------------------------------------
    // Unread data without copying it. nullptr if less than len bytes are stored, or
    // if they are not contiguous (they wrap around the end) : use GetData() then.
    // Valid until data is appended or the buffer is changed otherwise.
    // ConsumeData() does not invalidate it.
    const char* GetContiguousData(size_t len) const {
        if (!IsInitialized() || cumulated_len_ == 0 || len > cumulated_len_) {
            return nullptr;
        }
        const size_t read = (cur_read_ == buffer_len_) ? 0 : static_cast<size_t>(cur_read_);
        return (len <= buffer_len_ - read) ? storage_.data() + read : nullptr;
    }
    //-------------------------------------------------------------------------
    //for direct buffer write
    // Free space that is available in one piece, starting at GetLinearAppendPtr().
    // It can be smaller than GetTotalFreeSpace().
    uint64_t GetLinearFreeSpace() const {
        if (cumulated_len_ == buffer_len_) {
            return 0; //full (cur_read_ == cur_write_ is possible in the middle)
        }
        if (cur_write_ == buffer_len_) {
            //cur_write_ is at last position
            return buffer_len_ - cumulated_len_;
        }
        if (cur_read_ < cur_write_) {
            return buffer_len_ - cur_write_;
        }
        if (cur_read_ > cur_write_) {
            return cur_read_ - cur_write_;
        }
        return buffer_len_ - cur_write_;
    }

    //-------------------------------------------------------------------------
    //for direct buffer write
    // Where the next data must be written. nullptr if not initialized.
    char* GetLinearAppendPtr() {
        if (!IsInitialized()) {
            return nullptr;
        }
        if (cur_write_ == buffer_len_ && buffer_len_ != cumulated_len_) {
            //cur_write_ is at last position and buffer has free space
            //-> append at 0  
            //cur_write_ -> 버퍼 마지막 위치하고, 버퍼에 공간이 존재. -> 처음에 저장
            //XXX dangerous XXX 
            //this is not a simple get function, cur_write_ changes !!
            cur_write_ = 0;
        }
        return storage_.data() + cur_write_;
    }

    //-------------------------------------------------------------------------
    // Call this after writing len bytes to GetLinearAppendPtr() : they belong to the data now.
    // len must not exceed GetLinearFreeSpace().
    void IncreaseData(size_t len) {
        assert(IsInitialized());
        assert(len <= buffer_len_ - cumulated_len_);
        assert(len <= GetLinearFreeSpace());
        cur_write_ += len;
        if (cur_write_ > buffer_len_) {
            cur_write_ -= buffer_len_;
        }
        cumulated_len_ += len;
        assert(cumulated_len_ <= buffer_len_);
    }

    //-------------------------------------------------------------------------
    //for direct buffer write
    // Call this before receiving the rest of a packet whose first part is stored.
    // Moves the unread data to the front if a packet of packet_len bytes does not fit between
    // the read position and the end : otherwise the packet would wrap around the end.
    // Does nothing if the unread data already wraps around the end.
    void MoveToFront(size_t packet_len) {
        const char* data = GetContiguousData(cumulated_len_);
        if (data == nullptr) {
            return;
        }
        const size_t read = static_cast<size_t>(data - storage_.data());
        if (packet_len <= buffer_len_ - read) {
            return;
        }
        std::memmove(storage_.data(), data, cumulated_len_);
        cur_read_ = 0;
        cur_write_ = cumulated_len_;
    }

#ifdef CUMBUFFER_DEBUG
    // Prints the state of the buffer.
    void    DebugPos(int line) {
        std::cout <<"line [" <<line
            <<"] cur_read_=" << cur_read_  
            <<", cur_write_="  << cur_write_ 
            <<", cumulated_len_=" << cumulated_len_ 
            <<", buffer_len_=" << buffer_len_
            <<"\n";
    }
#else
    void DebugPos(int ) {}
#endif

    //-------------------------------------------------------------------------
    // Removes all data. The size of the buffer does not change.
    void ReSet() {
        cumulated_len_ = 0;
        cur_read_ = 0;
        cur_write_ = 0;
        err_msg_.clear();
    }

    //-------------------------------------------------------------------------
    // Increases the buffer size to new_capacity and then copies existing data.
    // returns false if new_capacity is smaller than now, or if there is not enough memory :
    // the buffer is unchanged then.
    bool IncreaseBufferAndCopyExisting(size_t new_capacity) {
        if (!IsInitialized() || new_capacity < buffer_len_ || new_capacity == 0) {
            err_msg_ = "invalid capacity";
            return false;
        }
        try {
            std::vector<char> replacement(new_capacity, '\0');

            const size_t read_pos = static_cast<size_t>(cur_read_);
            // cur_write_ < cur_read_ : free space (or unread data) wraps.
            // Keeping the cursors would be wrong after the capacity changes.
            const bool need_linearize = cur_write_ < cur_read_ ||
                (cumulated_len_ != 0 &&
                 (read_pos == buffer_len_ ||
                  cumulated_len_ > buffer_len_ - read_pos));

            if (need_linearize) {
                const size_t tail = buffer_len_ - read_pos;
                const size_t first = cumulated_len_ < tail ? cumulated_len_ : tail;
                if (first != 0) {
                    std::memcpy(replacement.data(), storage_.data() + read_pos, first);
                }
                const size_t second = cumulated_len_ - first;
                if (second != 0) {
                    std::memcpy(replacement.data() + first, storage_.data(), second);
                }
                cur_read_ = 0;
                cur_write_ = cumulated_len_;
            } else {
                std::memcpy(replacement.data(), storage_.data(), buffer_len_);
            }

            storage_.swap(replacement);
            buffer_len_ = new_capacity;
            return true;
        } catch (const std::bad_alloc&) {
            err_msg_ = "alloc failed";
            return false;
        } catch (const std::length_error&) {
            err_msg_ = "alloc failed";
            return false;
        }
    }

    //-------------------------------------------------------------------------
    // The reason of the last failure.
    const char* GetErrMsg() const { return err_msg_.c_str(); }

private:
    //-------------------------------------------------------------------------
    // other becomes uninitialized.
    void MoveFrom(CumBuffer& other) noexcept {
        err_msg_ = std::move(other.err_msg_);
        storage_ = std::move(other.storage_);
        buffer_len_ = other.buffer_len_;
        cumulated_len_ = other.cumulated_len_;
        cur_read_ = other.cur_read_;
        cur_write_ = other.cur_write_;
        is_infinite_buffer_ = other.is_infinite_buffer_;

        other.storage_.clear();
        other.buffer_len_ = 0;
        other.is_infinite_buffer_ = false;
        other.ReSet();
    }

    //-------------------------------------------------------------------------
    bool IsInitialized() const { return buffer_len_ != 0 && storage_.size() == buffer_len_; }

    //-------------------------------------------------------------------------
    // If the allocation fails, the former buffer is unchanged.
    cumbuffer::OP_RESULT Initialize(size_t capacity, bool auto_grow) {
        if (capacity == 0) {
            err_msg_ = "invalid length";
            return cumbuffer::OP_RSLT_INVALID_LEN;
        }
        try {
            std::vector<char> replacement(capacity, '\0');
            storage_.swap(replacement);
            buffer_len_ = capacity;
            cumulated_len_ = 0;
            cur_read_ = 0;
            cur_write_ = 0;
            is_infinite_buffer_ = auto_grow;
            err_msg_.clear();
            return cumbuffer::OP_RSLT_OK;
        } catch (const std::bad_alloc&) {
            err_msg_ = "alloc failed";
            return cumbuffer::OP_RSLT_ALLOC_FAILED;
        } catch (const std::length_error&) {
            err_msg_ = "alloc failed";
            return cumbuffer::OP_RSLT_ALLOC_FAILED;
        }
    }

    //-------------------------------------------------------------------------
    // For InitAutoGrowing() only : doubles the size until data fits, and appends it.
    // normalize : moves the unread data to the front. Necessary if it wraps around the end, or if
    // the buffer is full. Otherwise the positions stay the same.
    cumbuffer::OP_RESULT GrowAndAppend(char* data, size_t len, bool normalize) {
        const size_t max_size = SIZE_MAX;
        if (len > max_size - cumulated_len_ || buffer_len_ > max_size / 2) {
            err_msg_ = "invalid length";
            return cumbuffer::OP_RSLT_INVALID_LEN;
        }
        const size_t required = cumulated_len_ + len;
        const size_t old_capacity = buffer_len_;
        size_t new_capacity = old_capacity * 2;
        while (new_capacity < required) {
            // len may be larger than the current capacity -> keep doubling
            new_capacity = (new_capacity > max_size / 2) ? required : new_capacity * 2;
        }
        if (len > new_capacity - static_cast<size_t>(cur_write_)) {
            // does not fit behind cur_write_ -> move unread data to the front
            normalize = true;
        }
        try {
            std::vector<char> replacement(new_capacity, '\0');
            size_t write_pos = static_cast<size_t>(cur_write_);
            size_t read_pos = static_cast<size_t>(cur_read_);

            if (normalize) {
                const size_t first = old_capacity - read_pos;
                if (first) {
                    std::memcpy(replacement.data(), storage_.data() + read_pos, first);
                }
                if (read_pos > 0) {
                    std::memcpy(replacement.data() + first, storage_.data(), read_pos);
                }
                std::memcpy(replacement.data() + cumulated_len_, data, len);
                read_pos = 0;
                write_pos = cumulated_len_ + len;
            } else {
                std::memcpy(replacement.data(), storage_.data(), old_capacity);
                std::memcpy(replacement.data() + write_pos, data, len);
                write_pos += len;
            }

            storage_.swap(replacement);
            buffer_len_ = new_capacity;
            cur_read_ = read_pos;
            cur_write_ = write_pos;
            cumulated_len_ += len;
            return cumbuffer::OP_RSLT_OK;
        } catch (const std::bad_alloc&) {
            err_msg_ = "alloc failed";
            return cumbuffer::OP_RSLT_ALLOC_FAILED;
        } catch (const std::length_error&) {
            err_msg_ = "alloc failed";
            return cumbuffer::OP_RSLT_ALLOC_FAILED;
        }
    }

    std::string err_msg_;
    std::vector<char> storage_;
    size_t buffer_len_ {0}; // capacity, 0 : not initialized
    size_t cumulated_len_ {0}; // length of the unread data
    // 0 ~ buffer_len_. At buffer_len_, the next byte is at position 0.
    // If both are equal, the buffer is empty or full : cumulated_len_ tells which.
    uint64_t cur_read_ {0}; // the next byte to read
    uint64_t cur_write_ {0}; // where the next byte is stored
    bool is_infinite_buffer_ {false}; // InitAutoGrowing() was called
};

#endif // CUMBUFFER_HPP
