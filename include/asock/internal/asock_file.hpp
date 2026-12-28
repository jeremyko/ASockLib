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
#include <system_error>

#include "asock_comm.hpp"

#if defined __APPLE__ || defined __linux__
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef WIN32
#include <share.h>
#include <sys/stat.h>
#endif

////////////////////////////////////////////////////////////////////////////////
namespace asock {

/// A file that is sent or received.
struct FileInfo {
    /// Identifies the file on this connection. Each side counts the files that it sends.
    uint32_t    id {0};
    /// The name without folders, UTF-8. If it was received, the peer has chosen it. It never
    /// contains / or \\, but an existing file may have the same name.
    std::string name;
    /// bytes
    uint64_t    size {0};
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
    AppendBigEndian(out, FILE_FRAME_FLAG | (FILE_FRAME_FIXED_LEN + content_len), HEADER_SIZE);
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
    return _wfsopen(path.c_str(), L"rbN", _SH_DENYNO); // N : not inherited by child processes
}
inline FILE* CreateNewFile(const NATIVE_PATH& path) {
    return _wfsopen(path.c_str(), L"wbxN", _SH_DENYWR);
}
inline bool RenameOver(const NATIVE_PATH& from, const NATIVE_PATH& to) {
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        return true;
    }
    errno = GetLastError() == ERROR_PATH_NOT_FOUND ? ENOENT : EACCES;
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
        if (path.empty()) {
            errno = 0;
            return Fail("the path is empty");
        }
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
/// @endcond
} //namespace
#endif
