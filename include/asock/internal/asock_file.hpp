/******************************************************************************
MIT License

Copyright (c) 2025 jung hyun, ko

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

#ifndef ASOCKFILE_HPP
#define ASOCKFILE_HPP

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <functional>
#include <system_error>

#include "asock_comm.hpp"
#include "asock_error.hpp"

#if defined __APPLE__ || defined __linux__
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef WIN32
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#endif

////////////////////////////////////////////////////////////////////////////////
namespace asock {

/// A file that is sent or received.
struct FileInfo {
    /// Set by asock. Each side counts the files that it sends on this connection : 1, 2, 3...
    /// Calls that returned false are not counted. The receiver gets the same number.
    uint32_t    id {0};
    /// The name without folders, UTF-8. If it was received, the peer has chosen it. It never
    /// contains / or \\, but an existing file may have the same name.
    std::string name;
    /// bytes
    uint64_t    size {0};
    /// The path on this computer, the peer never gets it. Sender : what you gave to asock.
    /// Receiver : what OnFileOffered() has returned, empty before that.
    std::string path;
};

/// @cond INTERNAL
//-----------------------------------------------------------------------------
// The frames of a file. They are sent between the packets of the user :
//   header (4 bytes) : FILE_FRAME_FLAG + length of the rest
//   type (1 byte), file id (4 bytes), content
// All numbers are big endian. Former versions of asock refuse these frames, because the length
// is larger than MAX_PROTOCOL_DATA_LEN.
enum class EnumFileFrame : unsigned char {
    FRAME_BEGIN  = 1, // size of the file (8 bytes), name
    FRAME_DATA   = 2, // the next part of the file, 1 ~ FILE_CHUNK_LEN bytes
    FRAME_END    = 3, // no content. Everything was sent.
    FRAME_ABORT  = 4, // no content. The sender can not go on.
    FRAME_RESULT = 5  // EnumFileResult (1 byte). The answer of the receiver.
};

enum class EnumFileResult : unsigned char {
    RESULT_SAVED   = 0,
    RESULT_REFUSED = 1, // the user of the receiver does not want it
    RESULT_FAILED  = 2  // the receiver can not save it
};

const uint32_t FILE_FRAME_FLAG      = 0x80000000;
const size_t   FILE_FRAME_FIXED_LEN = 5;         // type and file id
const size_t   FILE_CHUNK_LEN       = 64 * 1024;
const size_t   MAX_FILE_NAME_LEN    = 1024;
const size_t   MAX_FILE_FRAME_LEN   = FILE_FRAME_FIXED_LEN + FILE_CHUNK_LEN;

// header_value : the result of ParseHeader()
inline bool IsFileFrame(size_t header_value) {
    return (header_value & FILE_FRAME_FLAG) != 0;
}
// returns the length after the header. The caller must check MAX_FILE_FRAME_LEN.
inline size_t GetFileFrameLen(size_t header_value) {
    return header_value & ~static_cast<size_t>(FILE_FRAME_FLAG);
}

//-----------------------------------------------------------------------------
// A received frame. Only the members of its type are valid.
struct FileFrame {
    EnumFileFrame  type {EnumFileFrame::FRAME_ABORT};
    uint32_t       id {0};
    uint64_t       file_size {0};                         // FRAME_BEGIN
    std::string    name;                                  // FRAME_BEGIN
    const char*    data {nullptr};                        // FRAME_DATA : inside the received data
    size_t         data_len {0};                          // FRAME_DATA
    EnumFileResult result {EnumFileResult::RESULT_FAILED};  // FRAME_RESULT
};

//-----------------------------------------------------------------------------
inline void AppendBigEndian(std::vector<char>* out, uint64_t value, size_t byte_cnt) {
    for (size_t i = byte_cnt; i > 0; i--) {
        out->push_back(static_cast<char>((value >> (8 * (i - 1))) & 0xFF));
    }
}
inline uint64_t ReadBigEndian(const char* data, size_t byte_cnt) {
    uint64_t value = 0;
    for (size_t i = 0; i < byte_cnt; i++) {
        value = (value << 8) | static_cast<unsigned char>(data[i]);
    }
    return value;
}

//-----------------------------------------------------------------------------
// Appends a complete frame, with the header.
inline void AppendFileFrame(std::vector<char>* out, EnumFileFrame type, uint32_t id,
                            const char* content = nullptr, size_t content_len = 0) {
    AppendBigEndian(out, FILE_FRAME_FLAG | (FILE_FRAME_FIXED_LEN + content_len), ASOCK_HEADER_SIZE);
    out->push_back(static_cast<char>(type));
    AppendBigEndian(out, id, 4);
    if (content_len > 0) {
        out->insert(out->end(), content, content + content_len);
    }
}
inline void AppendFileBegin(std::vector<char>* out, const FileInfo& file) {
    std::vector<char> content;
    AppendBigEndian(&content, file.size, 8);
    content.insert(content.end(), file.name.begin(), file.name.end());
    AppendFileFrame(out, EnumFileFrame::FRAME_BEGIN, file.id, content.data(), content.size());
}
inline void AppendFileResult(std::vector<char>* out, uint32_t id, EnumFileResult result) {
    const char content = static_cast<char>(result);
    AppendFileFrame(out, EnumFileFrame::FRAME_RESULT, id, &content, 1);
}

//-----------------------------------------------------------------------------
// The user of the receiver may append the name to a folder : it must not lead to another one.
// Both separators are refused on all platforms, the peer may run on another one.
inline bool IsValidFileName(const std::string& name) {
    if (name.empty() || name.length() > MAX_FILE_NAME_LEN || name == "." || name == "..") {
        return false;
    }
    for (char ch : name) {
        const unsigned char byte = static_cast<unsigned char>(ch); // char may be signed
        if (byte < 0x20 || byte == 0x7F || ch == '/' || ch == '\\') {
            return false;
        }
    }
    return true;
}

//-----------------------------------------------------------------------------
// data : the frame without the header
// returns false if it is malformed : the connection must be closed.
inline bool ParseFileFrame(const char* data, size_t len, FileFrame* frame) {
    if (len < FILE_FRAME_FIXED_LEN || len > MAX_FILE_FRAME_LEN) {
        return false;
    }
    const char* content = data + FILE_FRAME_FIXED_LEN;
    const size_t content_len = len - FILE_FRAME_FIXED_LEN;
    frame->type = static_cast<EnumFileFrame>(static_cast<unsigned char>(data[0]));
    frame->id = static_cast<uint32_t>(ReadBigEndian(data + 1, 4));
    switch (frame->type) {
    case EnumFileFrame::FRAME_BEGIN:
        if (content_len <= 8 || content_len > 8 + MAX_FILE_NAME_LEN) {
            return false;
        }
        frame->file_size = ReadBigEndian(content, 8);
        frame->name.assign(content + 8, content_len - 8);
        return IsValidFileName(frame->name);
    case EnumFileFrame::FRAME_DATA:
        frame->data = content;
        frame->data_len = content_len;
        return content_len > 0;
    case EnumFileFrame::FRAME_END:
    case EnumFileFrame::FRAME_ABORT:
        return content_len == 0;
    case EnumFileFrame::FRAME_RESULT:
        if (content_len != 1 ||
            static_cast<unsigned char>(content[0]) >
            static_cast<unsigned char>(EnumFileResult::RESULT_FAILED)) {
            return false;
        }
        frame->result = static_cast<EnumFileResult>(static_cast<unsigned char>(content[0]));
        return true;
    }
    return false; // unknown type
}

//-----------------------------------------------------------------------------
// The functions of the system that need the path of a file.
// Windows : a path is UTF-8. If it is not valid UTF-8, it is in the code page of the system.
#ifdef WIN32
typedef std::wstring NATIVE_PATH;

inline NATIVE_PATH ToNativePath(const std::string& path) {
    UINT code_page = CP_UTF8;
    int len = MultiByteToWideChar(code_page, MB_ERR_INVALID_CHARS, path.data(),
                                  (int)path.length(), NULL, 0);
    if (len <= 0) {
        code_page = CP_ACP;
        len = MultiByteToWideChar(code_page, 0, path.data(), (int)path.length(), NULL, 0);
    }
    if (len <= 0) {
        return NATIVE_PATH();
    }
    NATIVE_PATH native(len, L'\0');
    MultiByteToWideChar(code_page, 0, path.data(), (int)path.length(), &native[0], len);
    return native;
}
// The part after the last separator, UTF-8
inline std::string GetFileName(const NATIVE_PATH& path) {
    const size_t pos = path.find_last_of(L"\\/:");
    const std::wstring name = pos == std::wstring::npos ? path : path.substr(pos + 1);
    const int len = WideCharToMultiByte(CP_UTF8, 0, name.data(), (int)name.length(),
                                        NULL, 0, NULL, NULL);
    if (len <= 0) {
        return std::string();
    }
    std::string utf8(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, name.data(), (int)name.length(), &utf8[0], len, NULL, NULL);
    return utf8;
}
inline bool GetSizeOfFile(const NATIVE_PATH& path, bool* is_file, uint64_t* size) {
    struct _stat64 status;
    if (_wstat64(path.c_str(), &status) != 0) {
        return false;
    }
    *is_file = (status.st_mode & _S_IFMT) == _S_IFREG;
    *size = static_cast<uint64_t>(status.st_size);
    return true;
}
inline FILE* OpenToRead(const NATIVE_PATH& path) {
    // FILE_SHARE_DELETE : the user may delete the file in OnFileSent(), while another thread is
    // still reading the piece that is not sent any more.
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD last_err = GetLastError();
        errno = last_err == ERROR_FILE_NOT_FOUND || last_err == ERROR_PATH_NOT_FOUND ?
                ENOENT : EACCES;
        return nullptr;
    }
    const int fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd == -1) {
        CloseHandle(handle);
        return nullptr;
    }
    FILE* file = _fdopen(fd, "rb");
    if (file == nullptr) {
        _close(fd); // closes the handle too
    }
    return file;
}
inline FILE* CreateNewFile(const NATIVE_PATH& path) {
    return _wfsopen(path.c_str(), L"wbxN", _SH_DENYWR); // N : not inherited by child processes
}
inline bool RenameOver(const NATIVE_PATH& from, const NATIVE_PATH& to) {
    // Other programs, for example a virus scanner, may have opened one of the files for a moment :
    // try again, for about half a second.
    DWORD last_err = 0;
    for (int i = 0; i < 30; i++) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            return true;
        }
        last_err = GetLastError();
        if (last_err != ERROR_ACCESS_DENIED && last_err != ERROR_SHARING_VIOLATION) {
            break;
        }
        Sleep(10);
    }
    errno = last_err == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
    return false;
}
inline void DeleteFileIfExists(const NATIVE_PATH& path) {
    DeleteFileW(path.c_str());
}
#else
typedef std::string NATIVE_PATH;

inline NATIVE_PATH ToNativePath(const std::string& path) {
    return path;
}
inline std::string GetFileName(const NATIVE_PATH& path) {
    const size_t pos = path.find_last_of('/');
    return pos == std::string::npos ? path : path.substr(pos + 1);
}
inline bool GetSizeOfFile(const NATIVE_PATH& path, bool* is_file, uint64_t* size) {
    struct stat status;
    if (stat(path.c_str(), &status) != 0) {
        return false;
    }
    *is_file = S_ISREG(status.st_mode);
    *size = static_cast<uint64_t>(status.st_size);
    return true;
}
inline FILE* OpenToRead(const NATIVE_PATH& path) {
    return fopen(path.c_str(), "rb");
}
inline FILE* CreateNewFile(const NATIVE_PATH& path) {
    return fopen(path.c_str(), "wbx");
}
inline bool RenameOver(const NATIVE_PATH& from, const NATIVE_PATH& to) {
    return rename(from.c_str(), to.c_str()) == 0;
}
inline void DeleteFileIfExists(const NATIVE_PATH& path) {
    unlink(path.c_str());
}
#endif

//-----------------------------------------------------------------------------
// Reads a file that is being sent, piece by piece. Not thread safe.
class FileReader {
public :
    FileReader() {}
    ~FileReader() {
        Close();
    }
    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;

    //-------------------------------------------------------------------------
    // Sets name and size of file. returns false if it failed, see GetErrMsg().
    bool Open(const std::string& path, FileInfo* file) {
        Close();
        const NATIVE_PATH native_path = ToNativePath(path);
        bool is_file = false;
        uint64_t size = 0;
        errno = 0;
        if (!GetSizeOfFile(native_path, &is_file, &size)) {
            return Fail("can not open", path);
        }
        // Opening something else, for example a pipe, could wait forever.
        if (!is_file) {
            errno = 0;
            return Fail("not a file", path);
        }
        const std::string name = GetFileName(native_path);
        if (!IsValidFileName(name)) {
            errno = 0;
            return Fail("invalid file name", path);
        }
        file_ = OpenToRead(native_path);
        if (file_ == nullptr) {
            return Fail("can not open", path);
        }
        setvbuf(file_, NULL, _IONBF, 0); // large pieces are read
        path_ = path;
        remaining_len_ = size;
        file->name = name;
        file->size = size;
        file->path = path;
        return true;
    }

    //-------------------------------------------------------------------------
    // Reads the next piece. Exactly the size that Open() has reported is read, even if the file
    // grows meanwhile. read_len : 0 if everything was read.
    // returns false if it failed, or if the file is shorter now. See GetErrMsg().
    bool Read(char* buffer, size_t buffer_len, size_t* read_len) {
        *read_len = 0;
        if (file_ == nullptr) {
            errno = 0;
            return Fail("not open", path_);
        }
        const size_t len = static_cast<size_t>((std::min<uint64_t>)(buffer_len, remaining_len_));
        if (len == 0) {
            return true;
        }
        errno = 0;
        if (fread(buffer, 1, len, file_) != len) {
            return Fail(ferror(file_) ? "can not read" : "the file became shorter", path_);
        }
        remaining_len_ -= len;
        *read_len = len;
        return true;
    }

    //-------------------------------------------------------------------------
    uint64_t GetRemainingLen() const {
        return remaining_len_;
    }
    void Close() {
        if (file_ != nullptr) {
            fclose(file_);
            file_ = nullptr;
        }
        remaining_len_ = 0;
    }
    std::string GetErrMsg() const {
        return err_msg_;
    }

private :
    // Always returns false. errno 0 : there is no reason of the system
    bool Fail(const std::string& what, const std::string& path) {
        const int err = errno;
        err_msg_ = "file error [" + what + " : " + path;
        if (err != 0) {
            err_msg_ += " : " + std::generic_category().message(err);
        }
        err_msg_ += "]";
        return false;
    }

    FILE*       file_ {nullptr};
    std::string path_;
    uint64_t    remaining_len_ {0};
    std::string err_msg_;
};

//-----------------------------------------------------------------------------
// Saves a file that is being received. Not thread safe.
// It is written into a temporary file in the same folder. Only if it is complete, it gets the
// name that the user wants : nobody sees an incomplete file with this name.
class FileWriter {
public :
    FileWriter() {}
    ~FileWriter() {
        Discard();
    }
    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;

    //-------------------------------------------------------------------------
    // size : the size of the complete file
    // returns false if it failed, see GetErrMsg().
    bool Open(const std::string& path, uint64_t size) {
        Discard();
        path_ = path;
        remaining_len_ = size;
        err_msg_.clear();
        if (path.empty()) {
            errno = 0;
            return Fail("the path is empty");
        }
#ifdef WIN32
        // "a:b" is not a file with this name, but a hidden stream of the file a. The name of
        // the peer may contain it, it is allowed on other platforms.
        // Dots and spaces at the end are ignored : "a.exe." would be saved as a.exe.
        const size_t separator_pos = path.find_last_of("\\/");
        if (path.find(':', separator_pos == std::string::npos ? 0 : separator_pos) !=
            std::string::npos || path.back() == '.' || path.back() == ' ') {
            errno = 0;
            return Fail("invalid file name");
        }
#endif
        // Another connection or process may be receiving a file with the same path.
        for (int i = 0; i < 1000 && file_ == nullptr; i++) {
            static std::atomic<uint32_t> last_number{0};
            temp_path_ = ToNativePath(path + "." + std::to_string(++last_number) + ".part");
            errno = 0;
            file_ = CreateNewFile(temp_path_);
            if (file_ == nullptr && errno != EEXIST) {
                break;
            }
        }
        if (file_ == nullptr) {
            return Fail("can not create");
        }
        setvbuf(file_, NULL, _IONBF, 0); // large pieces are written
        return true;
    }

    //-------------------------------------------------------------------------
    // Appends the next piece.
    // returns false if it failed, or if the file would be larger than expected. See GetErrMsg().
    bool Write(const char* data, size_t len) {
        errno = 0;
        if (file_ == nullptr) {
            return Fail("not open");
        }
        if (len > remaining_len_) {
            return Fail("more data than expected");
        }
        if (fwrite(data, 1, len, file_) != len) {
            return Fail("can not write");
        }
        remaining_len_ -= len;
        return true;
    }

    //-------------------------------------------------------------------------
    // Everything was written : the file gets its name. An existing file is replaced.
    // returns false if it failed or if data is missing, see GetErrMsg(). Nothing is left then.
    bool Commit() {
        errno = 0;
        if (file_ == nullptr) {
            return Fail("not open");
        }
        if (remaining_len_ != 0) {
            Discard();
            errno = 0;
            return Fail("data is missing");
        }
        const bool is_closed = fclose(file_) == 0;
        file_ = nullptr;
        if (!is_closed || !RenameOver(temp_path_, ToNativePath(path_))) {
            Fail("can not save"); // before errno changes
            DeleteFileIfExists(temp_path_);
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // Deletes what was written. Has no effect after Commit().
    void Discard() {
        if (file_ != nullptr) {
            fclose(file_);
            file_ = nullptr;
            DeleteFileIfExists(temp_path_);
        }
    }
    uint64_t GetRemainingLen() const {
        return remaining_len_;
    }
    std::string GetErrMsg() const {
        return err_msg_;
    }

private :
    // Always returns false. errno 0 : there is no reason of the system
    bool Fail(const std::string& what) {
        const int err = errno;
        err_msg_ = "file error [" + what + " : " + path_;
        if (err != 0) {
            err_msg_ += " : " + std::generic_category().message(err);
        }
        err_msg_ += "]";
        return false;
    }

    FILE*       file_ {nullptr};
    std::string path_;
    NATIVE_PATH temp_path_;
    uint64_t    remaining_len_ {0};
    std::string err_msg_;
};

//-----------------------------------------------------------------------------
// A file that is being sent. Only the thread that is sending uses the reader.
struct OutgoingFile {
    FileInfo   info;
    FileReader reader;
    bool       is_begun {false};   // FRAME_BEGIN was sent. Needs ctx_lock.
    bool       is_aborted {false}; // FRAME_ABORT was sent. Needs ctx_lock.
};

// The files of one connection, see Context::files.
struct FileTransfer {
    // Sending. These need ctx_lock.
    std::deque<std::shared_ptr<OutgoingFile>> to_send;   // the first one is being sent
    std::deque<std::shared_ptr<OutgoingFile>> to_answer; // sent, FRAME_RESULT is missing
    uint32_t last_id {0};
    bool     is_sender_active {false}; // see StartFileSender()
    // How much of Context::pending_send_size may be FRAME_RESULT. Too high if a part of it was
    // sent already : it starts again when nothing is waiting. Needs ctx_lock.
    size_t   waiting_answer_size {0};

    // Receiving. Only the thread that handles the received data uses these.
    enum class EnumState {
        NO_FILE,
        SAVING,
        IGNORING // the result was already sent, but the peer did not know it yet
    };
    EnumState  state {EnumState::NO_FILE};
    FileInfo   receiving;
    FileWriter writer;
};

// The pieces that are sent before other events of the same thread are handled.
const int FILE_PIECES_AT_ONCE = 4;
// A peer that does not receive, but goes on offering files, must not use more memory than
// SetMaxPendingSendSize() and this.
const size_t MAX_FILE_ANSWER_SIZE = 1024 * 1024;

/// @endcond
//-----------------------------------------------------------------------------
/// The callbacks for sending and receiving files, for all servers and clients.
/// To send a file, see SendFileById() of the servers and SendFileToServer() of the clients.
/// TCP, TLS, IPC only. Both sides need asock 2.4.0 or later : a former version disconnects.
class ASockFileBase : public ASockErrorBase {
public :
    /// @cond INTERNAL
    virtual ~ASockFileBase() {}
    /// @endcond
    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for the result of a file that you have sent.
    /// It is invoked instead of OnFileSent(), see there for the details.
    /// Call this before running the server / connecting the client.
    /// @return false if cb is null
    bool SetCbOnFileSent(std::function<void(Context*, const FileInfo&, bool)> cb) {
        if (cb == nullptr) {
            SetFileErrMsg("callback is null");
            return false;
        }
        cb_on_file_sent_ = cb;
        return true;
    }
    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback that decides if a file is received.
    /// It is invoked instead of OnFileOffered(), see there for the details.
    /// Call this before running the server / connecting the client.
    /// @return false if cb is null
    bool SetCbOnFileOffered(std::function<std::string(Context*, const FileInfo&)> cb) {
        if (cb == nullptr) {
            SetFileErrMsg("callback is null");
            return false;
        }
        cb_on_file_offered_ = cb;
        return true;
    }
    //-------------------------------------------------------------------------
    /// Composition usage : sets the callback for a file that was received.
    /// It is invoked instead of OnFileReceived(), see there for the details.
    /// Call this before running the server / connecting the client.
    /// @return false if cb is null
    bool SetCbOnFileReceived(std::function<void(Context*, const FileInfo&, bool)> cb) {
        if (cb == nullptr) {
            SetFileErrMsg("callback is null");
            return false;
        }
        cb_on_file_received_ = cb;
        return true;
    }

private :
    /// Inheritance usage : override this to get the result of a file that you have sent.
    /// Invoked once for every call of SendFileById() or SendFileToServer() that returned true, in
    /// the same order. Not if you called StopServer() or Disconnect() before.
    /// Parameters : the connection, the file, and the result. true : the peer has saved the
    /// complete file. false : it was refused, could not be read or saved, or the connection was
    /// lost. In that case this is invoked before the disconnected callback.
    virtual void OnFileSent(Context*, const FileInfo&, bool) {}
    /// Inheritance usage : override this to receive files. By default, all files are refused.
    /// The peer wants to send this file. Return the path where it is saved, with the name of the
    /// file. An existing file is replaced, the folder must exist. Windows : the path is UTF-8.
    /// Until the file is complete, it has another name in the same folder (*.part).
    /// The peer has chosen the name and the size : check them. Do not wait here.
    /// @return empty : refuse the file. OnFileReceived() is not invoked then.
    virtual std::string OnFileOffered(Context*, const FileInfo&) { return std::string(); }
    /// Inheritance usage : override this to be notified of received files.
    /// Invoked once for every file that you accepted. Not if you called StopServer() or
    /// Disconnect() before.
    /// Parameters : the connection, the file, and the result. true : the complete file is saved
    /// at FileInfo::path. false : it could not be saved, or the peer did not send all of it.
    /// Nothing is left of it, and a former file with this path was not changed.
    virtual void OnFileReceived(Context*, const FileInfo&, bool) {}
    /// @cond INTERNAL

    // nullptr : OnFileSent(), OnFileOffered(), OnFileReceived() are invoked instead.
    std::function<void(Context*, const FileInfo&, bool)> cb_on_file_sent_ {nullptr};
    std::function<std::string(Context*, const FileInfo&)> cb_on_file_offered_ {nullptr};
    std::function<void(Context*, const FileInfo&, bool)> cb_on_file_received_ {nullptr};

    //-------------------------------------------------------------------------
    void NotifyFileSent(Context* ctx_ptr, const FileInfo& file, bool is_ok) {
        if (cb_on_file_sent_ != nullptr) {
            cb_on_file_sent_(ctx_ptr, file, is_ok);
        } else {
            OnFileSent(ctx_ptr, file, is_ok);
        }
    }
    void NotifyFileReceived(Context* ctx_ptr, const FileInfo& file, bool is_ok) {
        if (cb_on_file_received_ != nullptr) {
            cb_on_file_received_(ctx_ptr, file, is_ok);
        } else {
            OnFileReceived(ctx_ptr, file, is_ok);
        }
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held.
    // Would the next piece have to wait behind much other data? A user whose packet was refused
    // goes first : otherwise the pieces would fill the room that OnSendReady() waits for.
    static bool IsRoomForFile(const Context* ctx_ptr) {
        return ctx_ptr->pending_send_size <= FILE_CHUNK_LEN && !ctx_ptr->is_send_refused;
    }
    static bool IsFileConnectionAlive(const Context* ctx_ptr) {
        return ctx_ptr->is_connected && !ctx_ptr->is_disconnect_requested &&
               !ctx_ptr->is_disconnect_after_send && !ctx_ptr->is_tls_handshaking;
    }

protected :
    //-------------------------------------------------------------------------
    // Implemented for each platform.
    virtual void SetFileErrMsg(const std::string& err_msg) = 0;
    // ctx_lock must be held. frames : complete, with the headers. They are sent now or later,
    // after the packets that were already accepted.
    // returns false if it failed : the connection is closed.
    virtual bool SendFileFrames(Context* ctx_ptr, const std::vector<char>& frames) = 0;
    // ctx_lock must be held, is_sender_active is false.
    // From now on, the thread that handles this connection calls SendFilePieces() again and
    // again. returns false if it failed.
    virtual bool StartFileSender(Context* ctx_ptr) = 0;
    // ctx_lock must be held, is_sender_active is true. SendFilePieces() has nothing to do now.
    // is_finished false : much data is waiting. Go on when it was sent.
    virtual void StopFileSender(Context* ctx_ptr, bool is_finished) = 0;

    //-------------------------------------------------------------------------
    // ctx_lock must not be held : this uses the disk.
    // returns nullptr if the file can not be sent, the error message is set.
    std::shared_ptr<OutgoingFile> OpenFileToSend(const std::string& path) {
        std::shared_ptr<OutgoingFile> file = std::make_shared<OutgoingFile>();
        if (!file->reader.Open(path, &file->info)) {
            SetFileErrMsg(file->reader.GetErrMsg());
            return nullptr;
        }
        return file;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. The file is sent after the ones that were added before.
    // returns false if there is no connection, the error message is set.
    bool AddFileToSend(Context* ctx_ptr, const std::shared_ptr<OutgoingFile>& file) {
        if (!IsFileConnectionAlive(ctx_ptr)) {
            SetFileErrMsg("send error [not connected]");
            return false;
        }
        if (ctx_ptr->files == nullptr) {
            ctx_ptr->files = std::make_shared<FileTransfer>();
        }
        FileTransfer& files = *ctx_ptr->files;
        files.to_send.push_back(file);
        if (!files.is_sender_active && IsRoomForFile(ctx_ptr) && !StartFileSender(ctx_ptr)) {
            files.to_send.pop_back();
            return false;
        }
        file->info.id = ++files.last_id;
        return true;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must be held. Call this after waiting data was sent, and after NotifySendReady().
    void ResumeFileSender(Context* ctx_ptr) {
        if (ctx_ptr->files != nullptr && !ctx_ptr->files->is_sender_active &&
            !ctx_ptr->files->to_send.empty() && IsFileConnectionAlive(ctx_ptr) &&
            IsRoomForFile(ctx_ptr)) {
            ErrMsgRecorder recorder;
            if (!StartFileSender(ctx_ptr)) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE, recorder.GetMsg(),
                               EnumErrorLevel::LEVEL_ERROR);
                shutdown(ctx_ptr->socket, 2); // both directions : the file would wait forever
            }
        }
    }

    //-------------------------------------------------------------------------
    // ctx_lock must not be held. Only one thread at a time may call this for a connection.
    // Sends the next pieces, but not too many : other connections of this thread are waiting.
    // returns true if this must be called again, false if StopFileSender() was called or there
    // is nothing to do.
    bool SendFilePieces(Context* ctx_ptr) {
        std::vector<char> chunk;
        std::vector<char> frames;
        for (int i = 0; i < FILE_PIECES_AT_ONCE; i++) {
            std::shared_ptr<OutgoingFile> file;
            {//lock scope
                std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
                if (ctx_ptr->files == nullptr || !ctx_ptr->files->is_sender_active) {
                    return false;
                }
                const bool is_finished = ctx_ptr->files->to_send.empty() ||
                                         !IsFileConnectionAlive(ctx_ptr);
                if (is_finished || !IsRoomForFile(ctx_ptr)) {
                    StopFileSender(ctx_ptr, is_finished);
                    return false;
                }
                file = ctx_ptr->files->to_send.front();
            }
            // The disk may be slow : other threads can send packets meanwhile.
            chunk.resize(FILE_CHUNK_LEN);
            size_t chunk_len = 0;
            const bool is_read = file->reader.Read(chunk.data(), chunk.size(), &chunk_len);
            const bool is_last = !is_read || file->reader.GetRemainingLen() == 0;
            if (!is_read) {
                ReportWarning(ASOCK_WHERE, file->reader.GetErrMsg(), ctx_ptr);
            }
            if (is_last) {
                file->reader.Close();
            }
            frames.clear();
            if (!file->is_begun) { // only this thread changes it
                AppendFileBegin(&frames, file->info);
            }
            if (chunk_len > 0) {
                AppendFileFrame(&frames, EnumFileFrame::FRAME_DATA, file->info.id,
                                chunk.data(), chunk_len);
            }
            if (is_last) {
                AppendFileFrame(&frames, is_read ? EnumFileFrame::FRAME_END :
                                                   EnumFileFrame::FRAME_ABORT, file->info.id);
            }
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            if (ctx_ptr->files == nullptr || !IsFileConnectionAlive(ctx_ptr) ||
                ctx_ptr->files->to_send.empty() || ctx_ptr->files->to_send.front() != file) {
                continue; // disconnected, or the peer does not want this file
            }
            file->is_begun = true;
            if (is_last) {
                file->is_aborted = !is_read;
                ctx_ptr->files->to_answer.push_back(file);
                ctx_ptr->files->to_send.pop_front();
            }
            if (!SendFileFrames(ctx_ptr, frames)) {
                StopFileSender(ctx_ptr, true);
                return false;
            }
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // ctx_lock must not be held. Only the thread that handles the received data calls this.
    // data : a frame without the header
    // returns false if this connection must be closed.
    bool HandleFileFrame(Context* ctx_ptr, const char* data, size_t len) {
        FileFrame frame;
        if (!ParseFileFrame(data, len, &frame)) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, "invalid file frame received");
            return false;
        }
        std::shared_ptr<FileTransfer> files;
        {//lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            if (!IsFileConnectionAlive(ctx_ptr)) {
                return true; // the caller checks this too
            }
            if (ctx_ptr->files == nullptr) {
                ctx_ptr->files = std::make_shared<FileTransfer>();
            }
            files = ctx_ptr->files;
        }
        if (frame.type == EnumFileFrame::FRAME_RESULT) {
            return HandleFileResult(ctx_ptr, files.get(), frame);
        }
        if (frame.type == EnumFileFrame::FRAME_BEGIN) {
            return HandleFileBegin(ctx_ptr, files.get(), frame);
        }
        if (files->state == FileTransfer::EnumState::NO_FILE || files->receiving.id != frame.id) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, "unexpected file frame received");
            return false;
        }
        const bool is_saving = files->state == FileTransfer::EnumState::SAVING;
        if (frame.type == EnumFileFrame::FRAME_DATA) {
            if (!is_saving) {
                return true;
            }
            if (frame.data_len > files->writer.GetRemainingLen()) {
                SetCloseReason(ctx_ptr, ASOCK_WHERE, "more file data received than announced");
                return false;
            }
            return files->writer.Write(frame.data, frame.data_len) ||
                   FinishReceivedFile(ctx_ptr, files.get(), false,
                                      FileTransfer::EnumState::IGNORING);
        }
        // FRAME_END, FRAME_ABORT
        if (!is_saving) {
            files->state = FileTransfer::EnumState::NO_FILE;
            return true;
        }
        const bool is_end = frame.type == EnumFileFrame::FRAME_END;
        if (is_end && files->writer.GetRemainingLen() != 0) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, "less file data received than announced");
            return false;
        }
        return FinishReceivedFile(ctx_ptr, files.get(), is_end && files->writer.Commit(),
                                  FileTransfer::EnumState::NO_FILE);
    }

    //-------------------------------------------------------------------------
    // ctx_lock must not be held. The connection is closed : no more files are added.
    // The user gets the result of the files that are not finished. Must be called before the
    // disconnected callback.
    void FailFiles(Context* ctx_ptr) {
        std::shared_ptr<FileTransfer> files;
        {//lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            files.swap(ctx_ptr->files);
        }
        if (files == nullptr) {
            return;
        }
        if (files->state == FileTransfer::EnumState::SAVING) {
            files->state = FileTransfer::EnumState::NO_FILE;
            files->writer.Discard();
            NotifyFileReceived(ctx_ptr, files->receiving, false);
        }
        for (const std::shared_ptr<OutgoingFile>& file : files->to_answer) {
            NotifyFileSent(ctx_ptr, file->info, false);
        }
        for (const std::shared_ptr<OutgoingFile>& file : files->to_send) {
            NotifyFileSent(ctx_ptr, file->info, false);
        }
    }

private :
    //-------------------------------------------------------------------------
    // The peer wants to send a file.
    bool HandleFileBegin(Context* ctx_ptr, FileTransfer* files, const FileFrame& frame) {
        if (files->state == FileTransfer::EnumState::SAVING) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, "unexpected file frame received");
            return false;
        }
        files->receiving = FileInfo();
        files->receiving.id = frame.id;
        files->receiving.name = frame.name;
        files->receiving.size = frame.file_size;
        files->receiving.path = cb_on_file_offered_ != nullptr ?
                                cb_on_file_offered_(ctx_ptr, files->receiving) :
                                OnFileOffered(ctx_ptr, files->receiving);
        if (files->receiving.path.empty()) {
            files->state = FileTransfer::EnumState::IGNORING;
            return SendFileResult(ctx_ptr, frame.id, EnumFileResult::RESULT_REFUSED);
        }
        files->state = FileTransfer::EnumState::SAVING;
        return files->writer.Open(files->receiving.path, files->receiving.size) ||
               FinishReceivedFile(ctx_ptr, files, false, FileTransfer::EnumState::IGNORING);
    }

    //-------------------------------------------------------------------------
    // The file was saved, or that is not possible. Tells it to the peer and to the user.
    bool FinishReceivedFile(Context* ctx_ptr, FileTransfer* files, bool is_ok,
                            FileTransfer::EnumState next_state) {
        if (!is_ok) {
            // empty if the peer has sent FRAME_ABORT
            ReportWarning(ASOCK_WHERE, files->writer.GetErrMsg().empty() ?
                          "file error [the peer could not send the complete file]" :
                          files->writer.GetErrMsg(), ctx_ptr);
            files->writer.Discard();
        }
        files->state = next_state;
        const bool is_sent = SendFileResult(ctx_ptr, files->receiving.id,
                                            is_ok ? EnumFileResult::RESULT_SAVED :
                                                    EnumFileResult::RESULT_FAILED);
        NotifyFileReceived(ctx_ptr, files->receiving, is_ok);
        return is_sent;
    }

    //-------------------------------------------------------------------------
    // returns false if the connection must be closed
    bool SendFileResult(Context* ctx_ptr, uint32_t id, EnumFileResult result) {
        std::vector<char> frames;
        AppendFileResult(&frames, id, result);
        std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
        // The user may have disconnected in the callback.
        if (!IsFileConnectionAlive(ctx_ptr)) {
            return true;
        }
        if (ctx_ptr->pending_send_size == 0) {
            ctx_ptr->files->waiting_answer_size = 0;
        }
        ctx_ptr->files->waiting_answer_size += frames.size() + PENDING_SEND_ITEM_SIZE;
        return SendFileFrames(ctx_ptr, frames);
    }

    //-------------------------------------------------------------------------
    // The peer has saved a file of this side, or it does not want it.
    bool HandleFileResult(Context* ctx_ptr, FileTransfer* files, const FileFrame& frame) {
        std::shared_ptr<OutgoingFile> file;
        bool is_ok = frame.result == EnumFileResult::RESULT_SAVED;
        {//lock scope
            std::lock_guard<std::mutex> lock(ctx_ptr->ctx_lock);
            // The results arrive in the same order as the files.
            if (!files->to_answer.empty()) {
                file = files->to_answer.front();
                if (file->info.id == frame.id) {
                    files->to_answer.pop_front();
                } else {
                    file = nullptr;
                }
            } else if (!files->to_send.empty() && !is_ok) {
                file = files->to_send.front(); // the rest is not sent any more
                if (file->is_begun && file->info.id == frame.id) {
                    files->to_send.pop_front();
                } else {
                    file = nullptr;
                }
            }
            is_ok = is_ok && file != nullptr && !file->is_aborted;
        }
        if (file == nullptr) {
            SetCloseReason(ctx_ptr, ASOCK_WHERE, "unexpected file frame received");
            return false;
        }
        NotifyFileSent(ctx_ptr, file->info, is_ok);
        return true;
    }
    /// @endcond
};
} //namespace
#endif
