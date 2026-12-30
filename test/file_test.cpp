// The parts of the file transfer that do not need a connection : the frames, reading and
// writing files.
#include "asock/internal/asock_file.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <direct.h>
#include <process.h>
#define getpid _getpid
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using asock::EnumFileFrame;
using asock::EnumFileResult;
using asock::FileFrame;
using asock::FileInfo;
using asock::FileReader;
using asock::FileWriter;
using asock::ASOCK_HEADER_SIZE;

namespace {

std::string ToString(const std::vector<char>& data) {
    return std::string(data.begin(), data.end());
}

// Removes the header, and parses the rest.
bool Parse(const std::vector<char>& data, FileFrame* frame) {
    const size_t value = asock::ParseHeader(data.data());
    EXPECT_TRUE(asock::IsFileFrame(value));
    EXPECT_EQ(asock::GetFileFrameLen(value), data.size() - ASOCK_HEADER_SIZE);
    return asock::ParseFileFrame(data.data() + ASOCK_HEADER_SIZE, data.size() - ASOCK_HEADER_SIZE, frame);
}

std::string MakePattern(size_t len) {
    std::string data(len, '\0');
    for (size_t i = 0; i < len; i++) {
        data[i] = static_cast<char>(i * 7 + i / 251);
    }
    return data;
}

} // namespace

////////////////////////////////////////////////////////////////////////////////
// The frames
////////////////////////////////////////////////////////////////////////////////
// Every byte is checked : other versions and platforms must understand it.
TEST(FileFrameTest, BytesOnTheWire) {
    FileInfo file;
    file.id = 1;
    file.name = "a.txt";
    file.size = 5;
    std::vector<char> data;
    asock::AppendFileBegin(&data, file);
    EXPECT_EQ(ToString(data), std::string("\x80\x00\x00\x12\x01\x00\x00\x00\x01"
                                          "\x00\x00\x00\x00\x00\x00\x00\x05" "a.txt", 22));
    data.clear();
    asock::AppendFileFrame(&data, EnumFileFrame::FRAME_DATA, 1, "hello", 5);
    EXPECT_EQ(ToString(data), std::string("\x80\x00\x00\x0a\x02\x00\x00\x00\x01" "hello", 14));
    data.clear();
    asock::AppendFileFrame(&data, EnumFileFrame::FRAME_END, 1);
    EXPECT_EQ(ToString(data), std::string("\x80\x00\x00\x05\x03\x00\x00\x00\x01", 9));
    data.clear();
    asock::AppendFileFrame(&data, EnumFileFrame::FRAME_ABORT, 0xFEDCBA98);
    EXPECT_EQ(ToString(data), std::string("\x80\x00\x00\x05\x04\xFE\xDC\xBA\x98", 9));
    data.clear();
    asock::AppendFileResult(&data, 1, EnumFileResult::RESULT_REFUSED);
    EXPECT_EQ(ToString(data), std::string("\x80\x00\x00\x06\x05\x00\x00\x00\x01\x01", 10));
}

TEST(FileFrameTest, ParsesWhatWasBuilt) {
    FileFrame frame;
    FileInfo file;
    file.id = 0xFFFFFFFF;
    file.name = std::string(asock::MAX_FILE_NAME_LEN, 'n');
    file.size = 0xFEDCBA9876543210;
    std::vector<char> data;
    asock::AppendFileBegin(&data, file);
    ASSERT_TRUE(Parse(data, &frame));
    EXPECT_EQ(frame.type, EnumFileFrame::FRAME_BEGIN);
    EXPECT_EQ(frame.id, file.id);
    EXPECT_EQ(frame.name, file.name);
    EXPECT_EQ(frame.file_size, file.size);

    const std::string chunk = MakePattern(asock::FILE_CHUNK_LEN);
    data.clear();
    asock::AppendFileFrame(&data, EnumFileFrame::FRAME_DATA, 7, chunk.data(), chunk.size());
    EXPECT_EQ(data.size(), ASOCK_HEADER_SIZE + asock::MAX_FILE_FRAME_LEN);
    ASSERT_TRUE(Parse(data, &frame));
    EXPECT_EQ(frame.type, EnumFileFrame::FRAME_DATA);
    EXPECT_EQ(frame.id, 7u);
    EXPECT_TRUE(std::string(frame.data, frame.data_len) == chunk);

    for (EnumFileFrame type : {EnumFileFrame::FRAME_END, EnumFileFrame::FRAME_ABORT}) {
        data.clear();
        asock::AppendFileFrame(&data, type, 8);
        ASSERT_TRUE(Parse(data, &frame));
        EXPECT_EQ(frame.type, type);
        EXPECT_EQ(frame.id, 8u);
    }
    for (EnumFileResult result : {EnumFileResult::RESULT_SAVED, EnumFileResult::RESULT_REFUSED,
                                  EnumFileResult::RESULT_FAILED}) {
        data.clear();
        asock::AppendFileResult(&data, 9, result);
        ASSERT_TRUE(Parse(data, &frame));
        EXPECT_EQ(frame.type, EnumFileFrame::FRAME_RESULT);
        EXPECT_EQ(frame.result, result);
    }
}

TEST(FileFrameTest, RejectsMalformedFrames) {
    const std::string id("\x00\x00\x00\x01", 4);
    const std::string size(8, '\0');
    const std::vector<std::string> malformed = {
        std::string(),
        "\x03" + id.substr(1),                                      // too short
        std::string(1, '\0') + id,                                  // unknown types
        "\x06" + id,
        "\xFF" + id,
        "\x01" + id,                                                // no size
        "\x01" + id + size.substr(1),
        "\x01" + id + size,                                         // no name
        "\x01" + id + size + std::string(asock::MAX_FILE_NAME_LEN + 1, 'n'),
        "\x01" + id + size + std::string("a\0b", 3),
        "\x02" + id,                                                // no data
        "\x02" + id + std::string(asock::FILE_CHUNK_LEN + 1, 'd'),  // too long
        "\x03" + id + "x",                                          // unexpected content
        "\x04" + id + "x",
        "\x05" + id,                                                // no result
        "\x05" + id + "\x03",                                       // unknown result
        "\x05" + id + std::string(2, '\0'),
    };
    for (size_t i = 0; i < malformed.size(); i++) {
        FileFrame frame;
        EXPECT_FALSE(asock::ParseFileFrame(malformed[i].data(), malformed[i].size(), &frame)) << i;
    }
}

// "folder/" + name must stay in the folder.
TEST(FileFrameTest, RejectsNamesWithPath) {
    const std::vector<std::string> invalid = {
        ".", "..", "/", "../a.txt", "../../a.txt", "/etc/a.txt", "dir/a.txt", "a.txt/",
        "..\\a.txt", "C:\\a.txt", "\\\\server\\a.txt", "dir\\a.txt", "a\n.txt", "a\x1F", "a\x7F",
    };
    const std::vector<std::string> valid = {
        "a.txt", "a", "...", "..a", ".profile", "a..b", "a b.txt", "12:30.log",
        "\xED\x8C\x8C\xEC\x9D\xBC.txt", // Korean, UTF-8
    };
    for (const std::vector<std::string>* names : {&invalid, &valid}) {
        for (const std::string& name : *names) {
            FileInfo file;
            file.name = name;
            std::vector<char> data;
            asock::AppendFileBegin(&data, file);
            FileFrame frame;
            EXPECT_EQ(Parse(data, &frame), names == &valid) << name;
        }
    }
}

// The header of a packet never looks like a file.
TEST(FileFrameTest, PacketsAreNotFiles) {
    for (size_t len : {size_t(0), size_t(1), size_t(64 * 1024 * 1024), size_t(999999999)}) {
        asock::ST_HEADER header;
        asock::BuildHeader(&header, len);
        EXPECT_FALSE(asock::IsFileFrame(asock::ParseHeader(header.data_len)));
    }
}

////////////////////////////////////////////////////////////////////////////////
// Reading and writing
////////////////////////////////////////////////////////////////////////////////
class FileTest : public ::testing::Test {
  protected:
    void TearDown() override {
        for (const std::string& path : paths_) {
            asock::DeleteFileIfExists(asock::ToNativePath(path));
        }
    }
    // It is deleted at the end of the test.
    std::string Path(const std::string& name) {
        paths_.push_back("asock.file." + std::to_string(getpid()) + "." + name);
        return paths_.back();
    }
    static bool Exists(const asock::NATIVE_PATH& path) {
        bool is_file = false;
        uint64_t size = 0;
        return asock::GetSizeOfFile(path, &is_file, &size);
    }
    static bool Exists(const char* path) { return Exists(asock::ToNativePath(path)); }
    static void Save(const std::string& path, const std::string& data) {
        FileWriter writer;
        ASSERT_TRUE(writer.Open(path, data.size())) << writer.GetErrMsg();
        ASSERT_TRUE(writer.Write(data.data(), data.size())) << writer.GetErrMsg();
        ASSERT_TRUE(writer.Commit()) << writer.GetErrMsg();
    }
    static std::string Load(const std::string& path) {
        FileReader reader;
        FileInfo file;
        EXPECT_TRUE(reader.Open(path, &file)) << reader.GetErrMsg();
        std::string data(static_cast<size_t>(file.size), '\0');
        size_t len = 0;
        EXPECT_TRUE(reader.Read(&data[0], data.size(), &len)) << reader.GetErrMsg();
        EXPECT_EQ(len, data.size());
        return data;
    }
    // The number of temporary files of this path
    static int CountParts(const std::string& path) {
        int cnt = 0;
        for (int i = 0; i < 2000; i++) {
            cnt += Exists((path + "." + std::to_string(i) + ".part").c_str()) ? 1 : 0;
        }
        return cnt;
    }
  private:
    std::vector<std::string> paths_;
};

// As the transfer does it : both sides handle one piece after another.
TEST_F(FileTest, CopiesInPieces) {
    for (size_t size : {size_t(0), size_t(1), asock::FILE_CHUNK_LEN - 1, asock::FILE_CHUNK_LEN,
                        asock::FILE_CHUNK_LEN + 1, size_t(1000 * 1000)}) {
        const std::string data = MakePattern(size);
        const std::string from = Path("from");
        const std::string to = Path("to");
        Save(from, data);
        FileReader reader;
        FileWriter writer;
        FileInfo file;
        ASSERT_TRUE(reader.Open("./" + from, &file)) << reader.GetErrMsg();
        EXPECT_EQ(file.name, from); // without the folder
        EXPECT_EQ(file.size, size);
        ASSERT_TRUE(writer.Open(to, file.size)) << writer.GetErrMsg();
        std::vector<char> buffer(asock::FILE_CHUNK_LEN);
        size_t len = 0;
        size_t cnt = 0;
        while (reader.Read(buffer.data(), buffer.size(), &len) && len > 0) {
            ASSERT_TRUE(writer.Write(buffer.data(), len)) << writer.GetErrMsg();
            cnt++;
        }
        EXPECT_EQ(cnt, (size + asock::FILE_CHUNK_LEN - 1) / asock::FILE_CHUNK_LEN);
        EXPECT_EQ(reader.GetRemainingLen(), 0u);
        EXPECT_EQ(writer.GetRemainingLen(), 0u);
        ASSERT_TRUE(writer.Commit()) << writer.GetErrMsg();
        EXPECT_TRUE(Load(to) == data) << size;
        EXPECT_EQ(CountParts(to), 0);
    }
}

// Korean, UTF-8. The name must arrive as UTF-8 on all platforms.
TEST_F(FileTest, NameIsUtf8) {
    const std::string path = Path("\xED\x8C\x8C\xEC\x9D\xBC.txt");
    Save(path, "hello");
    FileReader reader;
    FileInfo file;
    ASSERT_TRUE(reader.Open(path, &file)) << reader.GetErrMsg();
    EXPECT_EQ(file.name, path);
#if defined(_WIN32)
    ASSERT_TRUE(reader.Open(".\\" + path, &file)) << reader.GetErrMsg();
    EXPECT_EQ(file.name, path);
    // A path that is not valid UTF-8 is in the code page of the system.
    if (GetACP() == 949) {
        std::string ansi_path = path;
        ansi_path.replace(ansi_path.find("\xED"), 6, "\xC6\xC4\xC0\xCF");
        ASSERT_TRUE(reader.Open(ansi_path, &file)) << reader.GetErrMsg();
        EXPECT_EQ(file.name, path);
    }
#endif
}

TEST_F(FileTest, ReaderReportsErrors) {
    FileReader reader;
    FileInfo file;
    EXPECT_FALSE(reader.Open(Path("missing"), &file));
    EXPECT_NE(reader.GetErrMsg().find("missing"), std::string::npos) << reader.GetErrMsg();
    EXPECT_FALSE(reader.Open("", &file));
    EXPECT_FALSE(reader.Open(".", &file)); // a folder
    EXPECT_NE(reader.GetErrMsg().find("not a file"), std::string::npos) << reader.GetErrMsg();
    char ch = 0;
    size_t len = 1;
    EXPECT_FALSE(reader.Read(&ch, 1, &len));
    EXPECT_EQ(len, 0u);
}

#if !defined(_WIN32)
// Allowed here, but the receiver would close the connection.
TEST_F(FileTest, ReaderRefusesInvalidNames) {
    for (const char* name : {"a\\b", "a\nb"}) {
        const std::string path = Path(name);
        Save(path, "hello");
        FileReader reader;
        FileInfo file;
        EXPECT_FALSE(reader.Open(path, &file));
        EXPECT_NE(reader.GetErrMsg().find("invalid file name"), std::string::npos)
            << reader.GetErrMsg();
    }
}
#endif

// The size was already announced : exactly this much must be sent.
TEST_F(FileTest, FileChangesWhileReading) {
    const std::string path = Path("changing");
    const std::string data = MakePattern(1000);
    std::vector<char> buffer(2000);
    size_t len = 0;
    FileInfo file;
    FileReader reader;
    Save(path, data);
    ASSERT_TRUE(reader.Open(path, &file));
    {
        FILE* appended = asock::OpenToRead(asock::ToNativePath(path)); // may be open twice
        ASSERT_NE(appended, nullptr);
        fclose(appended);
#if defined(_WIN32)
        appended = _wfsopen(asock::ToNativePath(path).c_str(), L"ab", _SH_DENYNO);
#else
        appended = fopen(path.c_str(), "ab");
#endif
        ASSERT_NE(appended, nullptr);
        fputs("more", appended);
        fclose(appended);
    }
    ASSERT_TRUE(reader.Read(buffer.data(), buffer.size(), &len));
    EXPECT_EQ(std::string(buffer.data(), len), data);
    ASSERT_TRUE(reader.Read(buffer.data(), buffer.size(), &len));
    EXPECT_EQ(len, 0u);

    ASSERT_TRUE(reader.Open(path, &file));
    EXPECT_EQ(file.size, 1004u);
#if defined(_WIN32)
    FILE* emptied = _wfsopen(asock::ToNativePath(path).c_str(), L"wb", _SH_DENYNO);
#else
    FILE* emptied = fopen(path.c_str(), "wb");
#endif
    ASSERT_NE(emptied, nullptr);
    fclose(emptied);
    EXPECT_FALSE(reader.Read(buffer.data(), buffer.size(), &len));
    EXPECT_NE(reader.GetErrMsg().find("shorter"), std::string::npos) << reader.GetErrMsg();
}

// The former file stays until the new one is complete.
TEST_F(FileTest, WriterReplacesOnlyWhenComplete) {
    const std::string path = Path("replaced");
    Save(path, "former");
    {
        FileWriter writer;
        ASSERT_TRUE(writer.Open(path, 3));
        ASSERT_TRUE(writer.Write("ne", 2));
        EXPECT_EQ(Load(path), "former");
        EXPECT_EQ(CountParts(path), 1);
        EXPECT_FALSE(writer.Commit()); // data is missing
        EXPECT_NE(writer.GetErrMsg().find("missing"), std::string::npos);
        EXPECT_EQ(CountParts(path), 0);
        ASSERT_TRUE(writer.Open(path, 3));
        ASSERT_TRUE(writer.Write("ne", 2));
        EXPECT_FALSE(writer.Write("ww", 2)); // more than expected
        writer.Discard();
        EXPECT_EQ(CountParts(path), 0);
        EXPECT_FALSE(writer.Write("n", 1)); // not open any more
        EXPECT_FALSE(writer.Commit());
        ASSERT_TRUE(writer.Open(path, 3));
        ASSERT_TRUE(writer.Write("ne", 2));
    } // the connection was lost
    EXPECT_EQ(CountParts(path), 0);
    EXPECT_EQ(Load(path), "former");
    Save(path, "new");
    EXPECT_EQ(Load(path), "new");
}

// Two connections receive a file with the same path : the last complete one stays.
TEST_F(FileTest, WritersWithSamePath) {
    const std::string path = Path("same");
    FileWriter first;
    FileWriter second;
    ASSERT_TRUE(first.Open(path, 5));
    ASSERT_TRUE(second.Open(path, 6));
    EXPECT_TRUE(first.Write("first", 5));
    EXPECT_TRUE(second.Write("second", 6));
    EXPECT_TRUE(first.Commit()) << first.GetErrMsg();
    EXPECT_EQ(Load(path), "first");
    EXPECT_TRUE(second.Commit()) << second.GetErrMsg();
    EXPECT_EQ(Load(path), "second");
    EXPECT_EQ(CountParts(path), 0);
}

#if defined(_WIN32)
// A virus scanner opens new files for a moment.
TEST_F(FileTest, WriterWaitsForOtherPrograms) {
    const std::string path = Path("busy");
    Save(path, "former");
    HANDLE opened = CreateFileW(asock::ToNativePath(path).c_str(), GENERIC_READ, FILE_SHARE_READ,
                                NULL, OPEN_EXISTING, 0, NULL);
    ASSERT_NE(opened, INVALID_HANDLE_VALUE);
    std::thread other([opened] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CloseHandle(opened);
    });
    Save(path, "new");
    other.join();
    EXPECT_EQ(Load(path), "new");
}
#endif

TEST_F(FileTest, WriterReportsErrors) {
    FileWriter writer;
    EXPECT_FALSE(writer.Open("", 1));
#if defined(_WIN32)
    EXPECT_FALSE(writer.Open(Path("a") + ":b", 1)); // would be a hidden stream of the file
    EXPECT_FALSE(writer.Open("./12:30.log", 1));
    EXPECT_FALSE(writer.Open(Path("a.exe") + ".", 1)); // would be saved as a.exe
    EXPECT_FALSE(writer.Open(Path("a.exe") + ". ", 1));
#endif
    const std::string path = Path("no_folder") + "/file";
    EXPECT_FALSE(writer.Open(path, 1));
    EXPECT_NE(writer.GetErrMsg().find("can not create"), std::string::npos) << writer.GetErrMsg();
    // The name belongs to a folder.
    const std::string folder = Path("folder");
#if defined(_WIN32)
    ASSERT_EQ(_mkdir(folder.c_str()), 0);
#else
    ASSERT_EQ(mkdir(folder.c_str(), 0700), 0);
#endif
    ASSERT_TRUE(writer.Open(folder, 1)) << writer.GetErrMsg();
    EXPECT_TRUE(writer.Write("x", 1));
    EXPECT_FALSE(writer.Commit());
    EXPECT_NE(writer.GetErrMsg().find("can not save"), std::string::npos) << writer.GetErrMsg();
    EXPECT_EQ(CountParts(folder), 0);
#if defined(_WIN32)
    EXPECT_EQ(_rmdir(folder.c_str()), 0);
#else
    EXPECT_EQ(rmdir(folder.c_str()), 0);
#endif
}
