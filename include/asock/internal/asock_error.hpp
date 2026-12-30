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

#ifndef ASOCKERROR_HPP
#define ASOCKERROR_HPP

#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "asock_address.hpp"
#include "asock_comm.hpp"

namespace asock {
/// How serious an error is, see ErrorInfo.
enum class EnumErrorLevel {
    /// It concerns the server or the client as a whole, for example a server that has stopped, or
    /// one of your callbacks is not used correctly.
    LEVEL_ERROR,
    /// It concerns one connection, one packet or one file, or one try to connect again. On the
    /// internet this is normal : everybody can send invalid data to a server.
    LEVEL_WARNING
};

/// An error that no function can tell you by its return value, see SetCbOnError().
struct ErrorInfo {
    /// Does it concern the whole server or client, or only one connection?
    EnumErrorLevel level {EnumErrorLevel::LEVEL_ERROR};
    /// What has happened, one line.
    std::string    msg;
    /// Server only : Context::connection_id of the client. 0 : it does not concern a client, or
    /// your callbacks do not know this client yet, for example because the handshake of TLS failed.
    uint64_t       connection_id {0};
    /// Server only : the client, for example "192.168.0.5:50012" or "[2001:db8::5]:50012".
    /// Empty if it does not concern a client. Clients of an IPC server have no address.
    std::string    client_address;
    /// The place in the source code of asock. Please add it if you report a bug.
    std::string    where;
};

/// @cond INTERNAL
//-----------------------------------------------------------------------------
// For ErrorInfo::where
#define ASOCK_WHERE asock::GetWhere(__FILE__, __func__, __LINE__)
inline std::string GetWhere(const char* file, const char* func, int line) {
    const std::string path = file;
    const size_t name_pos = path.find_last_of("/\\"); // npos + 1 is 0
    return path.substr(name_pos + 1) + ":" + func + ":" + std::to_string(line);
}

//-----------------------------------------------------------------------------
// While this exists, it gets every error message that the calling thread sets. GetLastErrMsg() can
// not be used for this : another thread may have replaced the message already.
class ErrMsgRecorder {
public :
    ErrMsgRecorder() : former_(Current()) {
        Current() = this;
    }
    ~ErrMsgRecorder() {
        Current() = former_;
    }
    ErrMsgRecorder(const ErrMsgRecorder&) = delete;
    ErrMsgRecorder& operator=(const ErrMsgRecorder&) = delete;
    // The last one. Empty : there was none
    const std::string& GetMsg() const {
        return msg_;
    }
    static void Record(const std::string& msg) {
        if (Current() != nullptr) {
            Current()->msg_ = msg;
        }
    }
private :
    // nullptr : nobody is interested in the messages of this thread.
    static ErrMsgRecorder*& Current() {
        static thread_local ErrMsgRecorder* current = nullptr;
        return current;
    }
    ErrMsgRecorder* former_;
    std::string     msg_;
};

//-----------------------------------------------------------------------------
// The last error message is written by several threads.
class LastErrMsg {
public :
    LastErrMsg& operator=(const std::string& msg) {
        ErrMsgRecorder::Record(msg);
        std::lock_guard<std::mutex> lock(lock_);
        msg_ = msg;
        return *this;
    }
    operator std::string() const {
        std::lock_guard<std::mutex> lock(lock_);
        return msg_;
    }
private :
    mutable std::mutex lock_;
    std::string msg_;
};
inline std::ostream& operator<<(std::ostream& os, const LastErrMsg& msg) {
    return os << static_cast<std::string>(msg);
}

/// @endcond
//-----------------------------------------------------------------------------
/// The callback for errors, for all servers and clients.
class ASockErrorBase {
public :
    /// @cond INTERNAL
    virtual ~ASockErrorBase() {}
    /// @endcond
    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for errors, for example to write them to your log.
    /// It is invoked instead of OnError(), see there for the details.
    /// Call this before running the server / connecting the client.
    /// @return false if cb is null
    bool SetCbOnError(std::function<void(const ErrorInfo&)> cb) {
        if (cb == nullptr) {
            err_msg_ = "callback is null";
            return false;
        }
        cb_on_error_ = cb;
        return true;
    }

private :
    /// Inheritance usage : override this to get the errors, for example to write them to your log.
    /// By default, errors (LEVEL_ERROR) are printed to stderr, and warnings are not printed.
    ///  - If a function returns false, this is not invoked : see GetLastErrMsg(). This is for what
    ///    happens in the threads of asock.
    ///  - If the server closes a connection because of an error, or if the client loses it, this
    ///    tells the reason. It is invoked before OnClientDisconnected() or
    ///    OnDisconnectedFromServer(). Not if the peer has just closed the connection.
    ///  - With SetAutoReconnect(), it is invoked for every try that fails.
    ///
    /// Several threads may invoke this at the same time. Do not wait here, like in all callbacks.
    /// Anybody who reaches a server can cause many warnings : take care that they do not fill
    /// your disk.
    virtual void OnError(const ErrorInfo& error) {
        if (error.level != EnumErrorLevel::LEVEL_ERROR) {
            return;
        }
        const std::string text = error.msg +
            (error.client_address.empty() ? "" : " (client " + error.client_address + ")");
#ifdef WIN32
        PrintErrMsg("(" + error.where + ") error : " + text + "\n");
#else
        PrintErrMsg("(" + error.where + ") error : " ASOCK_COLOR_RED + text +
                    ASOCK_COLOR_RESET "\n");
#endif
    }

    /// @cond INTERNAL
    std::function<void(const ErrorInfo&)> cb_on_error_ {nullptr}; // nullptr : OnError() is invoked
    std::mutex        close_reason_lock_; // for Context::close_reason of all connections
    std::atomic<bool> is_not_implemented_reported_ {false};

    //-------------------------------------------------------------------------
    // ctx_ptr : the connection, or nullptr if the error does not concern one
    void InvokeErrorHandler(ErrorInfo& error, const Context* ctx_ptr) {
        // The descriptions of windows end with a new line.
        while (!error.msg.empty() && (error.msg.back() == '\r' || error.msg.back() == '\n')) {
            error.msg.pop_back();
        }
        std::string ip;
        int port = 0;
        if (ctx_ptr != nullptr && IsServer()) {
            error.connection_id = ctx_ptr->connection_id;
            if (GetAddressText(ctx_ptr->client_addr, &ip, &port)) {
                error.client_address = (ip.find(':') == std::string::npos ? ip : "[" + ip + "]") +
                                       ":" + std::to_string(port);
            }
        }
        if (cb_on_error_ != nullptr) {
            cb_on_error_(error);
        } else {
            OnError(error);
        }
    }
    void Report(EnumErrorLevel level, const std::string& where, const std::string& msg,
                const Context* ctx_ptr) {
        err_msg_ = msg;
        ErrorInfo error;
        error.level = level;
        error.msg   = msg;
        error.where = where;
        InvokeErrorHandler(error, ctx_ptr);
    }

protected :
    LastErrMsg err_msg_ ; // see GetLastErrMsg()

    //-------------------------------------------------------------------------
    // Implemented for each platform. false : a client
    virtual bool IsServer() const = 0;

    //-------------------------------------------------------------------------
    // Tells the user about an error that no return value can tell. No lock may be held, except the
    // one that windows holds while a callback is running : see LockCallback().
    // where : ASOCK_WHERE. ctx_ptr : the connection, or nullptr if the error does not concern one
    void ReportError(const std::string& where, const std::string& msg,
                     const Context* ctx_ptr = nullptr) {
        Report(EnumErrorLevel::LEVEL_ERROR, where, msg, ctx_ptr);
    }
    void ReportWarning(const std::string& where, const std::string& msg,
                       const Context* ctx_ptr = nullptr) {
        Report(EnumErrorLevel::LEVEL_WARNING, where, msg, ctx_ptr);
    }
    // The user gets data, but there is no callback for it. Once, not for every packet.
    void ReportNotImplemented(const std::string& where, const std::string& name) {
        if (!is_not_implemented_reported_.exchange(true)) {
            ReportError(where, name + " not implemented");
        }
    }

    //-------------------------------------------------------------------------
    // This connection can not be used any more, and the caller takes care that it is closed.
    // ReportCloseReason() tells it to the user : this may be called while ctx_lock is held.
    // Only the first reason of a connection counts, the others are its consequences.
    void SetCloseReason(Context* ctx_ptr, const std::string& where, const std::string& msg,
                        EnumErrorLevel level = EnumErrorLevel::LEVEL_WARNING) {
        err_msg_ = msg;
        std::lock_guard<std::mutex> lock(close_reason_lock_);
        if (ctx_ptr->close_reason == nullptr) {
            ctx_ptr->close_reason = std::make_shared<ErrorInfo>();
            ctx_ptr->close_reason->level = level;
            ctx_ptr->close_reason->msg   = msg;
            ctx_ptr->close_reason->where = where;
        }
    }
    // For a Context that is used again, and if the user has closed the connection meanwhile.
    std::shared_ptr<ErrorInfo> TakeCloseReason(Context* ctx_ptr) {
        std::shared_ptr<ErrorInfo> reason;
        std::lock_guard<std::mutex> lock(close_reason_lock_);
        reason.swap(ctx_ptr->close_reason);
        return reason;
    }
    // No lock may be held, see ReportError(). Call this before the disconnected callback.
    // Does nothing if there is no reason : the peer or the user has closed the connection.
    void ReportCloseReason(Context* ctx_ptr) {
        const std::shared_ptr<ErrorInfo> reason = TakeCloseReason(ctx_ptr);
        if (reason != nullptr) {
            InvokeErrorHandler(*reason, ctx_ptr);
        }
    }
    /// @endcond
};
} //namespace
#endif
