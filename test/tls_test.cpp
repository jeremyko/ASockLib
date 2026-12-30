// Tests of TLS. TlsTest : without sockets, two sessions are connected by memory.
// TlsSocketTest : ASockTlsServer and ASockTlsClient.
//
// The certificates are created here when the tests start, and deleted afterwards.
// No private key is kept in the repository.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#include "asock/asock_tls_client.hpp"
#include "asock/asock_tls_server.hpp"
#include "asock/asock_tls_websocket_client.hpp"
#include "asock/asock_tls_websocket_server.hpp"
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#if defined(_WIN32)
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

using asock::EnumTlsResult;
using asock::OpenSslContext;
using asock::TlsSession;

namespace {

const char* const SERVER_NAME = "asock.test";

struct KeyDeleter { void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); } };
struct CertDeleter { void operator()(X509* p) const { X509_free(p); } };
struct BioDeleter { void operator()(BIO* p) const { BIO_free(p); } };
using Key = std::unique_ptr<EVP_PKEY, KeyDeleter>;
using Cert = std::unique_ptr<X509, CertDeleter>;
using File = std::unique_ptr<BIO, BioDeleter>;

////////////////////////////////////////////////////////////////////////////////
Key CreateKey() {
    return Key(EVP_EC_gen("P-256"));
}

void AddExtension(X509* cert, X509* issuer, int nid, const char* value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
    X509_EXTENSION* extension = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
    ASSERT_NE(extension, nullptr);
    X509_add_ext(cert, extension, -1);
    X509_EXTENSION_free(extension);
}

// issuer nullptr : a CA that is signed by itself
Cert CreateCert(EVP_PKEY* key, const char* name, X509* issuer, EVP_PKEY* issuer_key,
                const char* alt_names, long valid_from, long valid_to) {
    static long serial = 0;
    Cert cert(X509_new());
    X509_set_version(cert.get(), X509_VERSION_3);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), ++serial);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), valid_from);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), valid_to);
    X509_set_pubkey(cert.get(), key);
    X509_NAME* subject = X509_NAME_new();
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>(name), -1, -1, 0);
    X509_set_subject_name(cert.get(), subject);
    X509_NAME_free(subject);
    X509* signer = issuer != nullptr ? issuer : cert.get();
    X509_set_issuer_name(cert.get(), X509_get_subject_name(signer));
    AddExtension(cert.get(), signer, NID_basic_constraints,
                 issuer != nullptr ? "critical,CA:FALSE" : "critical,CA:TRUE");
    if (alt_names != nullptr) {
        AddExtension(cert.get(), signer, NID_subject_alt_name, alt_names);
    }
    EXPECT_GT(X509_sign(cert.get(), issuer_key, EVP_sha256()), 0);
    return cert;
}

////////////////////////////////////////////////////////////////////////////////
class TlsTest : public ::testing::Test {
  protected:
    static void SetUpTestSuite() {
        const long day = 24 * 60 * 60;
        Key ca_key = CreateKey();
        Cert ca = CreateCert(ca_key.get(), "asock test ca", nullptr, ca_key.get(), nullptr,
                             -day, day);
        SaveCert("ca", ca.get());
        Key other_ca_key = CreateKey();
        SaveCert("other_ca", CreateCert(other_ca_key.get(), "other ca", nullptr,
                                        other_ca_key.get(), nullptr, -day, day).get());
        Key key = CreateKey();
        SaveKey("key", key.get(), nullptr);
        SaveKey("locked_key", key.get(), "secret");
        SaveKey("other_key", CreateKey().get(), nullptr);
        const char* names = "DNS:asock.test,IP:127.0.0.1,IP:::1";
        SaveCert("cert", CreateCert(key.get(), SERVER_NAME, ca.get(), ca_key.get(), names,
                                    -day, day).get());
        SaveCert("expired", CreateCert(key.get(), SERVER_NAME, ca.get(), ca_key.get(), names,
                                       -2 * day, -day).get());
        std::ofstream(Path("garbage")) << "this is not a certificate";
        saved_files_.push_back(Path("garbage"));
    }
    static void TearDownTestSuite() {
        for (const std::string& path : saved_files_) {
            std::remove(path.c_str());
        }
        saved_files_.clear();
    }

    static std::string Path(const std::string& name) {
        return "asock.tls." + std::to_string(getpid()) + "." + name + ".pem";
    }
    static asock::TlsServerOptions ServerOptions(const std::string& cert = "cert",
                                                 const std::string& key = "key") {
        asock::TlsServerOptions options;
        options.cert_file = Path(cert);
        options.key_file = Path(key);
        return options;
    }
    static asock::TlsClientOptions ClientOptions(const std::string& name = SERVER_NAME,
                                                 const std::string& ca = "ca") {
        asock::TlsClientOptions options;
        options.ca_file = Path(ca);
        options.server_name = name;
        return options;
    }

    void Create(const asock::TlsServerOptions& server_options,
                const asock::TlsClientOptions& client_options) {
        std::string err_msg;
        ASSERT_TRUE(server_ctx_.InitServer(server_options)) << server_ctx_.GetErrMsg();
        ASSERT_TRUE(client_ctx_.InitClient(client_options)) << client_ctx_.GetErrMsg();
        server_ = server_ctx_.CreateSession(&err_msg);
        ASSERT_NE(server_, nullptr) << err_msg;
        client_ = client_ctx_.CreateSession(&err_msg);
        ASSERT_NE(client_, nullptr) << err_msg;
    }

    // chunk : hand over this many bytes at once, as a slow network would do
    static size_t Move(TlsSession& from, TlsSession& to, size_t chunk = 1024 * 1024) {
        std::vector<char> data;
        EXPECT_TRUE(from.TakeEncrypted(&data));
        for (size_t pos = 0; pos < data.size(); pos += chunk) {
            EXPECT_TRUE(to.PutEncrypted(data.data() + pos, std::min<size_t>(chunk, data.size() - pos)));
        }
        return data.size();
    }

    // returns true if both sides completed it
    bool Handshake() {
        client_result_ = server_result_ = EnumTlsResult::TLS_NEED_MORE;
        for (int i = 0; i < 10; i++) {
            if (client_result_ == EnumTlsResult::TLS_NEED_MORE) {
                client_result_ = client_->Handshake();
            }
            Move(*client_, *server_);
            if (server_result_ == EnumTlsResult::TLS_NEED_MORE) {
                server_result_ = server_->Handshake();
            }
            Move(*server_, *client_);
        }
        return client_result_ == EnumTlsResult::TLS_OK &&
               server_result_ == EnumTlsResult::TLS_OK;
    }

    static std::string DecryptAll(TlsSession& session, EnumTlsResult* last_result = nullptr,
                                  size_t buffer_len = 1000) {
        std::string all;
        std::vector<char> buffer(buffer_len);
        size_t len = 0;
        EnumTlsResult result;
        while ((result = session.Decrypt(buffer.data(), buffer.size(), &len)) ==
               EnumTlsResult::TLS_OK) {
            all.append(buffer.data(), len);
        }
        if (last_result != nullptr) {
            *last_result = result;
        }
        return all;
    }

    OpenSslContext server_ctx_;
    OpenSslContext client_ctx_;
    std::unique_ptr<TlsSession> server_;
    std::unique_ptr<TlsSession> client_;
    EnumTlsResult server_result_ {EnumTlsResult::TLS_NEED_MORE};
    EnumTlsResult client_result_ {EnumTlsResult::TLS_NEED_MORE};

  private:
    static void SaveCert(const std::string& name, X509* cert) {
        File file(BIO_new_file(Path(name).c_str(), "w"));
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(PEM_write_bio_X509(file.get(), cert), 1);
        saved_files_.push_back(Path(name));
    }
    static void SaveKey(const std::string& name, EVP_PKEY* key, const char* passphrase) {
        File file(BIO_new_file(Path(name).c_str(), "w"));
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(PEM_write_bio_PKCS8PrivateKey(
                      file.get(), key, passphrase != nullptr ? EVP_aes_256_cbc() : nullptr,
                      nullptr, 0, nullptr, const_cast<char*>(passphrase)), 1);
        saved_files_.push_back(Path(name));
    }
    static std::vector<std::string> saved_files_;
};
std::vector<std::string> TlsTest::saved_files_;

} // namespace

////////////////////////////////////////////////////////////////////////////////
TEST_F(TlsTest, SendsBothDirections) {
    Create(ServerOptions(), ClientOptions());
    ASSERT_TRUE(Handshake()) << client_->GetErrMsg() << server_->GetErrMsg();
    ASSERT_TRUE(client_->Encrypt("request", 7));
    std::vector<char> encrypted;
    ASSERT_TRUE(client_->TakeEncrypted(&encrypted));
    EXPECT_EQ(std::string(encrypted.begin(), encrypted.end()).find("request"),
              std::string::npos);
    ASSERT_TRUE(server_->PutEncrypted(encrypted.data(), encrypted.size()));
    EXPECT_EQ(DecryptAll(*server_), "request");
    ASSERT_TRUE(server_->Encrypt("answer", 6));
    Move(*server_, *client_);
    EXPECT_EQ(DecryptAll(*client_), "answer");
}

// Data that is larger than one TLS record (16KB), and that arrives in small pieces.
TEST_F(TlsTest, SendsLargeDataInPieces) {
    Create(ServerOptions(), ClientOptions());
    ASSERT_TRUE(Handshake());
    std::string sent;
    for (int i = 0; i < 300 * 1000; i++) {
        sent += static_cast<char>(i * 7 + i / 251);
    }
    ASSERT_TRUE(client_->Encrypt(sent.data(), sent.size()));
    std::vector<char> encrypted;
    ASSERT_TRUE(client_->TakeEncrypted(&encrypted));
    std::string recved;
    for (size_t pos = 0; pos < encrypted.size(); pos += 1404) {
        ASSERT_TRUE(server_->PutEncrypted(encrypted.data() + pos,
                                          std::min<size_t>(1404, encrypted.size() - pos)));
        recved += DecryptAll(*server_);
    }
    EXPECT_TRUE(recved == sent);
}

TEST_F(TlsTest, HandshakeByteByByte) {
    Create(ServerOptions(), ClientOptions());
    EXPECT_EQ(client_->Handshake(), EnumTlsResult::TLS_NEED_MORE);
    std::vector<char> hello;
    ASSERT_TRUE(client_->TakeEncrypted(&hello));
    for (size_t i = 0; i < hello.size(); i++) {
        ASSERT_EQ(server_->Handshake(), EnumTlsResult::TLS_NEED_MORE) << i;
        ASSERT_TRUE(server_->PutEncrypted(&hello[i], 1));
    }
    EXPECT_TRUE(Handshake());
}

// The first packets may arrive together with the end of the handshake.
TEST_F(TlsTest, KeepsDataSentRightAfterHandshake) {
    Create(ServerOptions(), ClientOptions());
    client_->Handshake();
    Move(*client_, *server_);
    server_->Handshake();
    Move(*server_, *client_);
    ASSERT_EQ(client_->Handshake(), EnumTlsResult::TLS_OK);
    ASSERT_TRUE(client_->Encrypt("early", 5));
    Move(*client_, *server_);
    ASSERT_EQ(server_->Handshake(), EnumTlsResult::TLS_OK);
    EXPECT_EQ(DecryptAll(*server_), "early");
}

TEST_F(TlsTest, AcceptsIpAddressAsName) {
    Create(ServerOptions(), ClientOptions("127.0.0.1"));
    EXPECT_TRUE(Handshake()) << client_->GetErrMsg();
}

////////////////////////////////////////////////////////////////////////////////
TEST_F(TlsTest, RejectsUnknownCa) {
    Create(ServerOptions(), ClientOptions(SERVER_NAME, "other_ca"));
    EXPECT_FALSE(Handshake());
    EXPECT_EQ(client_result_, EnumTlsResult::TLS_FAILED);
    EXPECT_NE(client_->GetErrMsg().find("certificate"), std::string::npos);
    EXPECT_EQ(server_result_, EnumTlsResult::TLS_FAILED); // the client told it
}

TEST_F(TlsTest, RejectsOtherName) {
    Create(ServerOptions(), ClientOptions("other.test"));
    EXPECT_FALSE(Handshake());
    EXPECT_EQ(client_result_, EnumTlsResult::TLS_FAILED);
    EXPECT_NE(client_->GetErrMsg().find("hostname mismatch"), std::string::npos)
        << client_->GetErrMsg();
}

TEST_F(TlsTest, RejectsOtherIpAddress) {
    Create(ServerOptions(), ClientOptions("127.0.0.2"));
    EXPECT_FALSE(Handshake());
    EXPECT_EQ(client_result_, EnumTlsResult::TLS_FAILED);
}

TEST_F(TlsTest, RejectsExpiredCertificate) {
    Create(ServerOptions("expired"), ClientOptions());
    EXPECT_FALSE(Handshake());
    EXPECT_NE(client_->GetErrMsg().find("expired"), std::string::npos) << client_->GetErrMsg();
}

TEST_F(TlsTest, VerifiesNothingIfTurnedOff) {
    asock::TlsClientOptions options;
    options.is_verify_server = false;
    Create(ServerOptions("expired"), options);
    EXPECT_TRUE(Handshake()) << client_->GetErrMsg();
}

////////////////////////////////////////////////////////////////////////////////
TEST_F(TlsTest, RejectsPlainText) {
    Create(ServerOptions(), ClientOptions());
    const char packet[] = "\0\0\0\5hello";
    ASSERT_TRUE(server_->PutEncrypted(packet, sizeof(packet) - 1));
    EXPECT_EQ(server_->Handshake(), EnumTlsResult::TLS_FAILED);
    EXPECT_FALSE(server_->GetErrMsg().empty());
}

TEST_F(TlsTest, RejectsModifiedData) {
    Create(ServerOptions(), ClientOptions());
    ASSERT_TRUE(Handshake());
    ASSERT_TRUE(client_->Encrypt("request", 7));
    std::vector<char> encrypted;
    ASSERT_TRUE(client_->TakeEncrypted(&encrypted));
    encrypted.back() ^= 1;
    ASSERT_TRUE(server_->PutEncrypted(encrypted.data(), encrypted.size()));
    EnumTlsResult result;
    EXPECT_EQ(DecryptAll(*server_, &result), "");
    EXPECT_EQ(result, EnumTlsResult::TLS_FAILED);
}

TEST_F(TlsTest, ReportsCloseAfterData) {
    Create(ServerOptions(), ClientOptions());
    ASSERT_TRUE(Handshake());
    ASSERT_TRUE(client_->Encrypt("last", 4));
    client_->Close();
    Move(*client_, *server_);
    EnumTlsResult result;
    EXPECT_EQ(DecryptAll(*server_, &result), "last");
    EXPECT_EQ(result, EnumTlsResult::TLS_CLOSED);
}

TEST_F(TlsTest, CloseBeforeHandshakeSendsNothing) {
    Create(ServerOptions(), ClientOptions());
    server_->Close();
    std::vector<char> encrypted;
    EXPECT_TRUE(server_->TakeEncrypted(&encrypted));
    EXPECT_TRUE(encrypted.empty());
}

////////////////////////////////////////////////////////////////////////////////
TEST_F(TlsTest, ReportsInvalidServerFiles) {
    const char* const files[][2] = {
        {"missing", "key"}, {"garbage", "key"}, {"cert", "missing"}, {"cert", "garbage"},
        {"cert", "other_key"}, // belongs to another certificate
        {"cert", "locked_key"} // must not ask for the passphrase on the terminal
    };
    for (const auto& file : files) {
        EXPECT_FALSE(server_ctx_.InitServer(ServerOptions(file[0], file[1])));
        EXPECT_FALSE(server_ctx_.GetErrMsg().empty());
        std::string err_msg;
        EXPECT_EQ(server_ctx_.CreateSession(&err_msg), nullptr) << file[0] << file[1];
    }
    EXPECT_TRUE(server_ctx_.InitServer(ServerOptions())); // can be used again
}

TEST_F(TlsTest, ReportsInvalidClientOptions) {
    EXPECT_FALSE(client_ctx_.InitClient(ClientOptions("")));
    EXPECT_FALSE(client_ctx_.InitClient(ClientOptions(SERVER_NAME, "missing")));
    EXPECT_FALSE(client_ctx_.InitClient(ClientOptions(SERVER_NAME, "garbage")));
    EXPECT_FALSE(client_ctx_.GetErrMsg().empty());
}

////////////////////////////////////////////////////////////////////////////////
// with sockets
////////////////////////////////////////////////////////////////////////////////
namespace {

const char* const LOCAL_IP = "127.0.0.1";

bool WaitFor(const std::function<bool()>& is_done, int timeout_ms = 10000) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (!is_done()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

void CloseSocket(asock::SOCKET_T sock) {
#if defined(_WIN32)
    closesocket(sock);
#else
    close(sock);
#endif
}

// Listens, but never answers.
class SilentListener {
  public:
    // wanted_port 0 : any free port
    explicit SilentListener(unsigned short wanted_port = 0)
        : sock_(socket(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(wanted_port);
        if (wanted_port != 0) { // a server has used it just before
            int on = 1;
            setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof(on));
        }
        EXPECT_EQ(bind(sock_, (const sockaddr*)&addr, sizeof(addr)), 0);
        EXPECT_EQ(listen(sock_, 5), 0);
        asock::SOCKLEN_T len = sizeof(addr);
        EXPECT_EQ(getsockname(sock_, (sockaddr*)&addr, &len), 0);
        port = ntohs(addr.sin_port);
    }
    ~SilentListener() { CloseSocket(sock_); }
    asock::SOCKET_T Accept() { return accept(sock_, nullptr, nullptr); }
    unsigned short port {0};
  private:
    asock::SOCKET_T sock_;
};

////////////////////////////////////////////////////////////////////////////////
struct EchoServer {
    // The server must be the last member : it is destroyed first.
    std::atomic<int> connected_cnt{0};
    std::atomic<int> disconnected_cnt{0};
    std::atomic<int> recv_cnt{0};
    std::atomic<uint64_t> last_id{0};
    asock::ASockTlsServer server;

    EchoServer() {
        server.SetCbOnClientConnected([this](asock::Context* ctx_ptr) {
            last_id = ctx_ptr->connection_id;
            connected_cnt++;
        });
        server.SetCbOnClientDisconnected([this](asock::Context*) { disconnected_cnt++; });
        server.SetCbOnRecvedCompletePacket(
            [this](asock::Context* ctx_ptr, const char* data, size_t len) {
                recv_cnt++;
                return server.SendData(ctx_ptr, data, len);
            });
    }
};

struct Client {
    std::mutex lock;
    std::vector<std::string> received;
    std::atomic<size_t> recv_cnt{0};
    std::atomic<bool> is_disconnected{false};
    asock::ASockTlsClient client;

    Client() {
        client.SetCbOnRecvedCompletePacket([this](asock::Context*, const char* data, size_t len) {
            std::lock_guard<std::mutex> guard(lock);
            received.emplace_back(data, len);
            recv_cnt++;
            return true;
        });
        client.SetCbOnDisconnectedFromServer([this] { is_disconnected = true; });
    }
};

class TlsSocketTest : public TlsTest {
  protected:
#if defined(_WIN32)
    void SetUp() override {
        WSADATA wsa_data;
        ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa_data), 0); // for FreePort()
    }
    void TearDown() override {
        WSACleanup();
    }
#endif
    // The system chooses a port that nobody uses.
    static unsigned short FreePort() {
        return SilentListener().port;
    }
    void Run(EchoServer& echo, int handshake_timeout_secs = 10,
             const std::string& cert = "cert") {
        port_ = FreePort();
        asock::TlsServerOptions options = ServerOptions(cert);
        options.handshake_timeout_secs = handshake_timeout_secs;
        ASSERT_TRUE(echo.server.RunTlsServer(LOCAL_IP, port_, options))
            << echo.server.GetLastErrMsg();
    }
    bool IsServing() {
        Client peer;
        if (!peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions(), 3)) {
            return false;
        }
        peer.client.SendToServer("hi", 2);
        return WaitFor([&] { return peer.recv_cnt == 1; });
    }
    unsigned short port_ {0};
};

} // namespace

////////////////////////////////////////////////////////////////////////////////
TEST_F(TlsSocketTest, EchoManySizes) {
    EchoServer echo;
    Run(echo);
    Client peer;
    ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()))
        << peer.client.GetLastErrMsg();
    std::vector<std::string> sent;
    for (size_t len : {0, 1, 1399, 1400, 1401, 16380, 16384, 16385, 100000, 3000000, 5}) {
        sent.emplace_back(len, static_cast<char>('a' + sent.size()));
        ASSERT_TRUE(peer.client.SendToServer(sent.back().data(), len));
    }
    EXPECT_TRUE(WaitFor([&] { return peer.recv_cnt == sent.size(); }));
    peer.client.Disconnect();
    EXPECT_TRUE(peer.received == sent);
    EXPECT_TRUE(WaitFor([&] { return echo.disconnected_cnt == 1; }));
    EXPECT_EQ(echo.connected_cnt, 1);
    EXPECT_EQ(echo.server.GetCountOfClients(), 0);
}

TEST_F(TlsSocketTest, SendBatching) {
    EchoServer echo;
    echo.server.SetSendBatching(true);
    Run(echo);
    Client peer;
    ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
    std::vector<std::string> sent;
    for (int i = 0; i < 3000; i++) {
        sent.push_back(std::to_string(i) + std::string(i % 100 == 0 ? 70000 : i % 50, 'x'));
        ASSERT_TRUE(peer.client.SendToServer(sent.back().data(), sent.back().size()));
    }
    EXPECT_TRUE(WaitFor([&] { return peer.recv_cnt == sent.size(); }, 20000));
    peer.client.Disconnect();
    EXPECT_TRUE(peer.received == sent);
}

// Several threads send to the same connections while these receive.
TEST_F(TlsSocketTest, ManyClientsAndThreads) {
    EchoServer echo;
    Run(echo);
    const int client_cnt = 20;
    const int packet_cnt = 100;
    std::vector<std::unique_ptr<Client>> peers;
    std::vector<uint64_t> ids;
    for (int i = 0; i < client_cnt; i++) {
        peers.emplace_back(new Client);
        ASSERT_TRUE(peers.back()->client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
        ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == i + 1; }));
        ids.push_back(echo.last_id);
    }
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < packet_cnt; i++) {
                for (int c = 0; c < client_cnt; c++) {
                    const std::string data(1 + (i * 37 + t) % 3000, static_cast<char>('a' + t));
                    EXPECT_TRUE(t % 2 == 0 ?
                                peers[c]->client.SendToServer(data.data(), data.size()) :
                                echo.server.SendDataById(ids[c], data.data(), data.size()));
                }
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    for (auto& peer : peers) {
        EXPECT_TRUE(WaitFor([&] { return peer->recv_cnt == 4u * packet_cnt; }, 20000));
        peer->client.Disconnect();
        for (const std::string& data : peer->received) {
            ASSERT_EQ(data.find_first_not_of(data[0]), std::string::npos);
        }
    }
    EXPECT_TRUE(WaitFor([&] { return echo.disconnected_cnt == client_cnt; }));
}

// The data waits in memory, and arrives completely and in order.
TEST_F(TlsSocketTest, SlowPeer) {
    EchoServer echo;
    Run(echo);
    std::atomic<bool> is_blocked{true};
    std::atomic<size_t> recv_cnt{0};
    std::atomic<bool> is_order_ok{true};
    asock::ASockTlsClient client;
    client.SetCbOnRecvedCompletePacket([&](asock::Context*, const char* data, size_t len) {
        while (is_blocked) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const std::string expected = std::to_string(recv_cnt) + ":";
        if (len != 100000 || std::string(data, expected.size()) != expected) {
            is_order_ok = false;
        }
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
    ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == 1; }));
    for (int i = 0; i < 300; i++) {
        std::string data = std::to_string(i) + ":";
        data.resize(100000, 'x');
        ASSERT_TRUE(echo.server.SendDataById(echo.last_id, data.data(), data.size()));
    }
    size_t waiting = 0;
    ASSERT_TRUE(echo.server.GetPendingSendSizeById(echo.last_id, &waiting));
    EXPECT_GT(waiting, 0u);
    is_blocked = false;
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == 300; }, 20000));
    EXPECT_TRUE(is_order_ok);
    EXPECT_TRUE(WaitFor([&] {
        return echo.server.GetPendingSendSizeById(echo.last_id, &waiting) && waiting == 0;
    }));
    client.Disconnect();
}

// Refused packets must not damage the encrypted stream.
TEST_F(TlsSocketTest, PendingSendLimit) {
    EchoServer echo;
    echo.server.SetMaxPendingSendSize(1024 * 1024);
    Run(echo);
    std::atomic<bool> is_blocked{true};
    std::atomic<int> recv_cnt{0};
    asock::ASockTlsClient client;
    client.SetCbOnRecvedCompletePacket([&](asock::Context*, const char*, size_t) {
        while (is_blocked) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
    ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == 1; }));
    const std::string data(100000, 'x');
    int accepted_cnt = 0;
    int refused_cnt = 0;
    for (int i = 0; i < 1000 && refused_cnt < 10; i++) {
        echo.server.SendDataById(echo.last_id, data.data(), data.size()) ? accepted_cnt++
                                                                         : refused_cnt++;
    }
    EXPECT_EQ(refused_cnt, 10);
    is_blocked = false;
    EXPECT_TRUE(WaitFor([&] { return recv_cnt >= accepted_cnt; }, 20000));
    EXPECT_TRUE(client.SendToServer("hi", 2)); // still usable
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == accepted_cnt + 1; }));
    client.Disconnect();
}

// Sends more than the limit : goes on in the callback whenever a packet was refused.
TEST_F(TlsSocketTest, SendReady) {
    const int packet_cnt = 300;
    const std::string data(100000, 'x');
    int sent_cnt = 0;
    std::atomic<int> refused_cnt{0};
    std::atomic<int> ready_cnt{0};
    EchoServer echo;
    const std::function<void(asock::Context*)> send_more = [&](asock::Context* ctx_ptr) {
        for (; sent_cnt < packet_cnt; sent_cnt++) {
            if (!echo.server.SendData(ctx_ptr, data.data(), data.size())) {
                refused_cnt++;
                return;
            }
        }
    };
    echo.server.SetMaxPendingSendSize(1024 * 1024);
    echo.server.SetCbOnClientConnected(send_more);
    echo.server.SetCbOnSendReady([&](asock::Context* ctx_ptr) {
        ready_cnt++;
        send_more(ctx_ptr);
    });
    Run(echo);
    std::atomic<int> recv_cnt{0};
    asock::ASockTlsClient client;
    client.SetCbOnRecvedCompletePacket([&](asock::Context*, const char* recved, size_t len) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        EXPECT_TRUE(std::string(recved, len) == data);
        recv_cnt++;
        return true;
    });
    ASSERT_TRUE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == packet_cnt; }, 30000));
    EXPECT_GT(ready_cnt, 0);
    EXPECT_EQ(ready_cnt, refused_cnt);
    client.Disconnect();
    echo.server.StopServer(); // it still uses the variables above
}

// The first packets may arrive together with the end of the handshake.
TEST_F(TlsSocketTest, SendFile) {
    const std::string from = Path("file");
    std::string data;
    for (int i = 0; i < 5000000; i++) {
        data += static_cast<char>(i * 7 + i / 251);
    }
    std::ofstream(from, std::ios::binary) << data;
    std::atomic<int> sent_cnt{0};
    std::atomic<int> received_cnt{0};
    const auto count = [](std::atomic<int>* cnt) {
        return [cnt](asock::Context*, const asock::FileInfo&, bool is_ok) {
            *cnt += is_ok ? 1 : 100;
        };
    };
    EchoServer echo;
    echo.server.SetCbOnFileSent(count(&sent_cnt));
    echo.server.SetCbOnFileReceived(count(&received_cnt));
    echo.server.SetCbOnFileOffered([](asock::Context*, const asock::FileInfo& file) {
        return "server." + file.name;
    });
    Run(echo);
    Client peer;
    peer.client.SetCbOnFileSent(count(&sent_cnt));
    peer.client.SetCbOnFileReceived(count(&received_cnt));
    peer.client.SetCbOnFileOffered([](asock::Context*, const asock::FileInfo& file) {
        return "client." + file.name;
    });
    ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
    ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == 1; }));
    EXPECT_TRUE(peer.client.SendFileToServer(from));
    EXPECT_TRUE(echo.server.SendFileById(echo.last_id, from));
    EXPECT_TRUE(peer.client.SendToServer("packet", 6));
    EXPECT_TRUE(WaitFor([&] { return sent_cnt == 2 && peer.recv_cnt == 1; }, 20000));
    EXPECT_EQ(received_cnt, 2);
    peer.client.Disconnect();
    for (const std::string& path : {"server." + from, "client." + from, from}) {
        std::ifstream file(path, std::ios::binary);
        EXPECT_TRUE(std::string(std::istreambuf_iterator<char>(file),
                                std::istreambuf_iterator<char>()) == data) << path;
        file.close();
        std::remove(path.c_str());
    }
}

TEST_F(TlsSocketTest, SendsInConnectedCallback) {
    EchoServer echo;
    echo.server.SetCbOnClientConnected([&](asock::Context* ctx_ptr) {
        EXPECT_TRUE(echo.server.SendData(ctx_ptr, "welcome", 7));
    });
    Run(echo);
    for (int i = 0; i < 30; i++) {
        Client peer;
        ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
        ASSERT_TRUE(peer.client.SendToServer("first", 5));
        ASSERT_TRUE(WaitFor([&] { return peer.recv_cnt == 2; })) << i;
        peer.client.Disconnect();
        EXPECT_EQ(peer.received[0], "welcome");
        EXPECT_EQ(peer.received[1], "first");
    }
}

TEST_F(TlsSocketTest, DisconnectById) {
    EchoServer echo;
    Run(echo);
    Client peer;
    for (int i = 1; i <= 5; i++) { // the same client connects again
        peer.is_disconnected = false;
        ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
        ASSERT_TRUE(WaitFor([&] { return echo.connected_cnt == i; }));
        EXPECT_TRUE(echo.server.DisconnectById(echo.last_id));
        EXPECT_TRUE(WaitFor([&] { return peer.is_disconnected && echo.disconnected_cnt == i; }));
        EXPECT_FALSE(echo.server.SendDataById(echo.last_id, "x", 1));
        peer.client.Disconnect();
    }
}

// Everything arrives before the end of the connection.
TEST_F(TlsSocketTest, DisconnectAfterSend) {
    EchoServer echo;
    const std::string answer(5000000, 'a');
    echo.server.SetCbOnRecvedCompletePacket([&](asock::Context* ctx_ptr, const char*, size_t) {
        EXPECT_TRUE(echo.server.SendData(ctx_ptr, answer.data(), answer.size()));
        EXPECT_TRUE(echo.server.SendData(ctx_ptr, "end", 3));
        EXPECT_TRUE(echo.server.DisconnectAfterSendById(ctx_ptr->connection_id));
        EXPECT_FALSE(echo.server.SendData(ctx_ptr, "late", 4));
        return true;
    });
    Run(echo);
    Client peer;
    for (int i = 1; i <= 5; i++) { // the same client connects again
        peer.is_disconnected = false;
        peer.received.clear();
        ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
        ASSERT_TRUE(peer.client.SendToServer("go", 2));
        EXPECT_TRUE(WaitFor([&] { return peer.is_disconnected && echo.disconnected_cnt == i; }));
        peer.client.Disconnect();
        ASSERT_EQ(peer.received.size(), 2u);
        EXPECT_TRUE(peer.received[0] == answer);
        EXPECT_EQ(peer.received[1], "end");
    }
}

// The library sends and receives exactly the bytes of the user.
TEST_F(TlsSocketTest, RawMode) {
    for (const bool is_batching : {false, true}) {
        EchoServer echo;
        echo.server.SetRawMode(true);
        echo.server.SetSendBatching(is_batching);
        std::atomic<int> state_cnt{0};
        echo.server.SetCbOnRecvedRawData(
            [&](asock::Context* ctx_ptr, const char* data, size_t len) -> size_t {
                if (ctx_ptr->user_data == nullptr) {
                    state_cnt++;
                    ctx_ptr->user_data = std::make_shared<int>(0);
                }
                // messages of 1000 bytes
                return len >= 1000 && echo.server.SendData(ctx_ptr, data, 1000) ? 1000 : 0;
            });
        Run(echo);
        std::string received;
        std::atomic<size_t> received_len{0};
        asock::ASockTlsClient client;
        client.SetRawMode(true);
        client.SetCbOnRecvedRawData([&](asock::Context*, const char* data, size_t len) {
            received.append(data, len);
            received_len = received.size();
            return len;
        });
        std::string sent;
        for (int i = 0; i < 3000000; i++) {
            sent += static_cast<char>('a' + i / 7 % 26);
        }
        for (int i = 1; i <= 2; i++) {
            received.clear();
            received_len = 0;
            ASSERT_TRUE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
            for (size_t pos = 0; pos < sent.size();) {
                const size_t len = (std::min)(pos % 40000 + 1, sent.size() - pos);
                ASSERT_TRUE(client.SendToServer(sent.data() + pos, len));
                pos += len;
            }
            EXPECT_TRUE(WaitFor([&] { return received_len == sent.size(); }, 20000));
            client.Disconnect();
            EXPECT_TRUE(received == sent);
            EXPECT_TRUE(WaitFor([&] { return echo.disconnected_cnt == i; }));
            EXPECT_EQ(state_cnt, i);
        }
        EXPECT_EQ(echo.recv_cnt, 0);
    }
}

// The records of tls have nothing to do with the packets.
TEST_F(TlsSocketTest, PacketFormat) {
    for (const bool is_delimiter : {false, true}) {
        EchoServer echo;
        Client peer;
        if (is_delimiter) {
            ASSERT_TRUE(echo.server.SetPacketDelimiter("\r\n"));
            ASSERT_TRUE(peer.client.SetPacketDelimiter("\r\n"));
        } else {
            asock::PacketLengthField field;
            field.size = 3;
            ASSERT_TRUE(echo.server.SetPacketLengthField(field));
            ASSERT_TRUE(peer.client.SetPacketLengthField(field));
        }
        echo.server.SetCbOnRecvedCompletePacket(
            [&](asock::Context* ctx_ptr, const char* data, size_t len) {
                const std::string answer = std::string(data, len) + (is_delimiter ? "\r\n" : "");
                return echo.server.SendData(ctx_ptr, answer.data(), answer.size());
            });
        Run(echo);
        ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
        std::vector<std::string> sent;
        std::string stream;
        for (size_t i = 0; i < 300; i++) {
            const size_t len = i == 100 ? 3000000 : i * i % 40000;
            std::string packet(len, static_cast<char>('a' + i % 26));
            if (is_delimiter) {
                stream += packet + "\r\n";
            } else {
                packet = std::string{static_cast<char>(len >> 16), static_cast<char>(len >> 8),
                                     static_cast<char>(len)} + packet;
                stream += packet;
            }
            sent.push_back(packet);
        }
        for (size_t pos = 0; pos < stream.size();) { // the pieces are not the packets either
            const size_t len = (std::min)(pos % 50000 + 1, stream.size() - pos);
            ASSERT_TRUE(peer.client.SendToServer(stream.data() + pos, len));
            pos += len;
        }
        EXPECT_TRUE(WaitFor([&] { return peer.recv_cnt == sent.size(); }, 20000));
        peer.client.Disconnect();
        EXPECT_TRUE(peer.received == sent);
    }
}

////////////////////////////////////////////////////////////////////////////////
// wss:// : the protocol itself is tested in websocket_test.cpp
TEST_F(TlsSocketTest, WebSocket) {
    asock::ASockTlsWebSocketServer server;
    std::atomic<int> connected_cnt{0};
    std::atomic<int> disconnected_cnt{0};
    server.SetCbOnWebSocketRequest([](asock::Context*, const asock::WebSocketRequest& request) {
        return request.path == "/chat";
    });
    server.SetCbOnClientConnected([&](asock::Context* ctx_ptr) {
        connected_cnt++;
        EXPECT_TRUE(server.SendText(ctx_ptr, "welcome", 7));
    });
    server.SetCbOnClientDisconnected([&](asock::Context*) { disconnected_cnt++; });
    server.SetCbOnRecvedCompletePacket([&](asock::Context* ctx_ptr, const char* data, size_t len) {
        return server.SendBinary(ctx_ptr, data, len);
    });
    port_ = FreePort();
    asock::TlsServerOptions options = ServerOptions();
    EXPECT_FALSE(server.RunTlsWebSocketServer(LOCAL_IP, port_, ServerOptions("garbage")));
    options.handshake_timeout_secs = 1;
    ASSERT_TRUE(server.RunTlsWebSocketServer(LOCAL_IP, port_, options)) << server.GetLastErrMsg();

    const std::string request = " HTTP/1.1\r\nHost: asock.test\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    const std::string message(300000, 'm');
    std::string frame("\x82\xFF\x00\x00\x00\x00", 6); // binary, masked with zeros
    for (int shift = 24; shift >= 0; shift -= 8) {
        frame += static_cast<char>((message.size() >> shift) & 0xFF);
    }
    frame += std::string(4, '\0') + message;
    const std::string close_frame("\x88\x82\0\0\0\0\x03\xE8", 8);
    std::string expected("\x81\x07welcome\x82\x7F\0\0\0\0", 15);
    expected += frame.substr(6, 4) + message + std::string("\x88\x02\x03\xE8");

    struct RawClient {
        std::mutex lock;
        std::string received;
        std::atomic<bool> is_disconnected{false};
        asock::ASockTlsClient client;
        RawClient() {
            client.SetRawMode(true);
            client.SetCbOnRecvedRawData([this](asock::Context*, const char* data, size_t len) {
                std::lock_guard<std::mutex> guard(lock);
                received.append(data, len);
                return len;
            });
            client.SetCbOnDisconnectedFromServer([this] { is_disconnected = true; });
        }
        std::string Received() {
            std::lock_guard<std::mutex> guard(lock);
            return received;
        }
    };
    {
        RawClient peer;
        ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        EXPECT_EQ(connected_cnt, 0); // the handshake of tls is not enough
        EXPECT_EQ(server.GetCountOfClients(), 0);
        const std::string all = "GET /chat" + request + frame + close_frame;
        ASSERT_TRUE(peer.client.SendToServer(all.data(), all.size()));
        EXPECT_TRUE(WaitFor([&] { return peer.is_disconnected.load(); }));
        const std::string received = peer.Received();
        EXPECT_EQ(received.compare(0, 13, "HTTP/1.1 101 "), 0);
        const size_t head_end = received.find("\r\n\r\n");
        ASSERT_NE(head_end, std::string::npos);
        EXPECT_TRUE(received.substr(head_end + 4) == expected);
    }
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }));
    {
        RawClient peer;
        ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
        const std::string other = "GET /other" + request;
        ASSERT_TRUE(peer.client.SendToServer(other.data(), other.size()));
        EXPECT_TRUE(WaitFor([&] { return peer.is_disconnected.load(); }));
        EXPECT_EQ(peer.Received().compare(0, 22, "HTTP/1.1 403 Forbidden"), 0);
    }
    {
        RawClient silent; // completes only the handshake of tls
        ASSERT_TRUE(silent.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
        EXPECT_TRUE(WaitFor([&] { return silent.is_disconnected.load(); }));
        EXPECT_EQ(silent.Received(), "");
    }
    EXPECT_EQ(connected_cnt, 1);
    EXPECT_EQ(disconnected_cnt, 1);
    server.StopServer();
}

// The protocol itself is tested in websocket_client_test.cpp
TEST_F(TlsSocketTest, WebSocketClient) {
    asock::ASockTlsWebSocketServer server;
    std::atomic<int> connected_cnt{0};
    std::atomic<uint64_t> last_id{0};
    server.SetCbOnClientConnected([&](asock::Context* ctx_ptr) {
        last_id = ctx_ptr->connection_id;
        connected_cnt++;
    });
    server.SetCbOnRecvedCompletePacket([&](asock::Context* ctx_ptr, const char* data, size_t len) {
        return server.SendBinary(ctx_ptr, data, len);
    });
    port_ = FreePort();
    ASSERT_TRUE(server.RunTlsWebSocketServer(LOCAL_IP, port_, ServerOptions()))
        << server.GetLastErrMsg();
    const std::string port = std::to_string(port_);

    std::mutex lock;
    std::vector<std::string> received;
    std::atomic<size_t> recv_cnt{0};
    std::atomic<int> disconnected_cnt{0};
    asock::ASockTlsWebSocketClient client;
    client.SetCbOnRecvedCompletePacket([&](asock::Context*, const char* data, size_t len) {
        std::lock_guard<std::mutex> guard(lock);
        received.emplace_back(data, len);
        recv_cnt++;
        return true;
    });
    client.SetCbOnConnectedToServer([&] { EXPECT_TRUE(client.SendTextToServer("login", 5)); });
    client.SetCbOnDisconnectedFromServer([&] { disconnected_cnt++; });
    ASSERT_TRUE(client.SetAutoReconnect(10, 50));

    // never without encryption
    EXPECT_FALSE(client.InitTlsWebSocketClient("ws://127.0.0.1:" + port, ClientOptions("")));
    EXPECT_NE(client.GetLastErrMsg().find("begins with wss://"), std::string::npos);
    // The certificate contains 127.0.0.1, but not localhost.
    EXPECT_FALSE(client.InitTlsWebSocketClient("wss://localhost:" + port, ClientOptions("")));
    EXPECT_NE(client.GetLastErrMsg().find("certificate"), std::string::npos)
        << client.GetLastErrMsg();
    EXPECT_FALSE(client.InitTlsWebSocketClient("wss://127.0.0.1:" + port)); // unknown CA
    EXPECT_EQ(connected_cnt, 0);
    ASSERT_TRUE(client.InitTlsWebSocketClient("wss://127.0.0.1:" + port, ClientOptions("")))
        << client.GetLastErrMsg();

    std::vector<std::string> expected = {"login"};
    for (const size_t len : {0u, 125u, 126u, 65536u, 3000000u}) {
        expected.emplace_back(len, 'x');
        ASSERT_TRUE(client.SendBinaryToServer(expected.back().data(), len));
    }
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == expected.size(); }));
    EXPECT_TRUE(server.CloseWebSocketById(last_id, 1001, "restart"));
    EXPECT_TRUE(WaitFor([&] { return recv_cnt == expected.size() + 1; })); // connected again
    expected.push_back("login");
    EXPECT_EQ(disconnected_cnt, 1);
    EXPECT_TRUE(WaitFor([&] { return client.IsConnected(); }));

    EXPECT_TRUE(client.CloseWebSocket());
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 2; }));
    EXPECT_EQ(client.GetWebSocketCloseCode(), 1000);
    client.Disconnect();
    EXPECT_EQ(connected_cnt, 2);
    EXPECT_TRUE(received == expected);
    server.StopServer();
}

// The server speaks TLS, but it is a scripted one.
TEST_F(TlsSocketTest, WebSocketClientHandshakeAndDisconnect) {
    asock::ASockTlsServer server;
    std::mutex lock;
    std::string request;
    std::string frames;
    std::atomic<bool> is_answering{false};
    std::atomic<int> disconnected_cnt{0};
    server.SetRawMode(true);
    server.SetCbOnClientDisconnected([&](asock::Context*) { disconnected_cnt++; });
    server.SetCbOnRecvedRawData([&](asock::Context* ctx_ptr, const char* data, size_t len) {
        std::lock_guard<std::mutex> guard(lock);
        if (!request.empty()) {
            frames.append(data, len);
            return len;
        }
        if (is_answering) {
            request.assign(data, len);
            const std::string name = "Sec-WebSocket-Key: ";
            const std::string key = request.substr(request.find(name) + name.length(), 24);
            const std::string response = "HTTP/1.1 101 x\r\nUpgrade: websocket\r\n"
                "Connection: Upgrade\r\nSec-WebSocket-Accept: " +
                asock::GetWebSocketAcceptKey(key) + "\r\n\r\n";
            EXPECT_TRUE(server.SendData(ctx_ptr, response.data(), response.size()));
        }
        return len;
    });
    port_ = FreePort();
    ASSERT_TRUE(server.RunTlsServer(LOCAL_IP, port_, ServerOptions())) << server.GetLastErrMsg();
    const std::string url = "wss://127.0.0.1:" + std::to_string(port_) + "/a?b=c";

    asock::ASockTlsWebSocketClient client;
    EXPECT_FALSE(client.InitTlsWebSocketClient(url, ClientOptions(), 1));
    EXPECT_EQ(client.GetLastErrMsg(), "websocket handshake timeout");
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 1; }));

    is_answering = true;
    ASSERT_TRUE(client.InitTlsWebSocketClient(url, ClientOptions())) << client.GetLastErrMsg();
    client.Disconnect();
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 2; }));
    std::lock_guard<std::mutex> guard(lock);
    EXPECT_EQ(request.compare(0, 18, "GET /a?b=c HTTP/1."), 0) << request;
    // Disconnect() has told the server that this is the normal end.
    ASSERT_EQ(frames.length(), 8u);
    EXPECT_EQ(frames.substr(0, 2), "\x88\x82");
    EXPECT_EQ(frames[6] ^ frames[2], 0x03);
    EXPECT_EQ(static_cast<unsigned char>(frames[7] ^ frames[3]), 0xE8);
}

////////////////////////////////////////////////////////////////////////////////
// Without a server_name, the certificate must contain what the client connects to.
// The one of this test contains 127.0.0.1, but not localhost.
TEST_F(TlsSocketTest, VerifiesTheGivenHost) {
    EchoServer echo;
    Run(echo);
    asock::ASockTlsClient client;
    EXPECT_FALSE(client.InitTlsClient("localhost", port_, ClientOptions("")));
    EXPECT_NE(client.GetLastErrMsg().find("certificate"), std::string::npos)
        << client.GetLastErrMsg();
    EXPECT_TRUE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions("")))
        << client.GetLastErrMsg();
    client.Disconnect();
    EXPECT_TRUE(client.InitTlsClient("localhost", port_, ClientOptions()))
        << client.GetLastErrMsg();
    client.Disconnect();
}

TEST_F(TlsSocketTest, Ipv6) {
    EchoServer echo;
    port_ = FreePort();
    if (!echo.server.RunTlsServer("::1", port_, ServerOptions())) {
        GTEST_SKIP() << "no IPv6 on this computer : " << echo.server.GetLastErrMsg();
    }
    Client peer;
    ASSERT_TRUE(peer.client.InitTlsClient("::1", port_, ClientOptions("")))
        << peer.client.GetLastErrMsg();
    EXPECT_TRUE(peer.client.SendToServer("hi", 2));
    EXPECT_TRUE(WaitFor([&] { return peer.recv_cnt == 1; }));
    peer.client.Disconnect();
}

////////////////////////////////////////////////////////////////////////////////
TEST_F(TlsSocketTest, SocketOptions) {
    EchoServer echo;
    EXPECT_TRUE(echo.server.SetTcpNoDelay(true));
    Run(echo);
    Client peer;
    EXPECT_TRUE(peer.client.SetTcpNoDelay(true));
    ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()))
        << peer.client.GetLastErrMsg();
    EXPECT_TRUE(peer.client.SendToServer("hi", 2));
    EXPECT_TRUE(WaitFor([&] { return peer.recv_cnt == 1; }));
    bool is_on = false;
    EXPECT_TRUE(peer.client.GetSocketOption(IPPROTO_TCP, TCP_NODELAY, &is_on));
    EXPECT_TRUE(is_on);
    is_on = false;
    EXPECT_TRUE(echo.server.GetSocketOptionById(echo.last_id, IPPROTO_TCP, TCP_NODELAY, &is_on));
    EXPECT_TRUE(is_on);
    EXPECT_TRUE(echo.server.SetSocketOptionById(echo.last_id, IPPROTO_TCP, TCP_NODELAY, false));
    EXPECT_TRUE(echo.server.GetSocketOptionById(echo.last_id, IPPROTO_TCP, TCP_NODELAY, &is_on));
    EXPECT_FALSE(is_on);
    peer.client.Disconnect();
}

TEST_F(TlsSocketTest, ClientRefusesServer) {
    EchoServer echo;
    Run(echo);
    asock::ASockTlsClient client;
    EXPECT_FALSE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions(SERVER_NAME, "other_ca")));
    EXPECT_NE(client.GetLastErrMsg().find("certificate"), std::string::npos)
        << client.GetLastErrMsg();
    EXPECT_FALSE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions("other.test")));
    asock::TlsClientOptions system_ca; // it does not know the CA of this test
    system_ca.server_name = SERVER_NAME;
    EXPECT_FALSE(client.InitTlsClient(LOCAL_IP, port_, system_ca));
    EXPECT_FALSE(client.IsConnected());
    EXPECT_FALSE(client.SendToServer("x", 1));
    EXPECT_TRUE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
    client.Disconnect();
    EXPECT_TRUE(IsServing());
    EXPECT_TRUE(WaitFor([&] { return echo.disconnected_cnt == 2; }));
    EXPECT_EQ(echo.connected_cnt, 2); // only the ones that completed the handshake
}

TEST_F(TlsSocketTest, ClientRefusesExpiredCertificate) {
    EchoServer echo;
    Run(echo, 10, "expired");
    asock::ASockTlsClient client;
    EXPECT_FALSE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
    EXPECT_NE(client.GetLastErrMsg().find("expired"), std::string::npos)
        << client.GetLastErrMsg();
    asock::TlsClientOptions options;
    options.is_verify_server = false;
    EXPECT_TRUE(client.InitTlsClient(LOCAL_IP, port_, options)) << client.GetLastErrMsg();
    client.Disconnect();
}

// The user does not know these connections, but the error tells who it was.
TEST_F(TlsSocketTest, HandshakeErrorsAreReported) {
    std::mutex lock;
    std::vector<asock::ErrorInfo> errors;
    std::atomic<size_t> error_cnt{0};
    EchoServer echo;
    ASSERT_TRUE(echo.server.SetCbOnError([&](const asock::ErrorInfo& error) {
        std::lock_guard<std::mutex> guard(lock);
        errors.push_back(error);
        error_cnt++;
    }));
    Run(echo, 1);
    asock::ASockTcpClient plain_client; // no TLS
    ASSERT_TRUE(plain_client.InitTcpClient(LOCAL_IP, port_));
    ASSERT_TRUE(plain_client.SendToServer("this is not a handshake", 23));
    ASSERT_TRUE(WaitFor([&] { return error_cnt == 1; }));
    asock::ASockTlsClient client; // does not trust the server
    EXPECT_FALSE(client.InitTlsClient(LOCAL_IP, port_, ClientOptions(SERVER_NAME, "other_ca")));
    ASSERT_TRUE(WaitFor([&] { return error_cnt == 2; }));
    asock::ASockTcpClient silent_client;
    ASSERT_TRUE(silent_client.InitTcpClient(LOCAL_IP, port_));
    ASSERT_TRUE(WaitFor([&] { return error_cnt == 3; }));
    EXPECT_TRUE(IsServing());
    plain_client.Disconnect();
    silent_client.Disconnect();
    echo.server.StopServer();

    ASSERT_EQ(errors.size(), 3u);
    EXPECT_EQ(errors[0].msg.find("tls handshake error ["), 0u) << errors[0].msg;
    EXPECT_NE(errors[1].msg.find("unknown ca"), std::string::npos) << errors[1].msg;
    EXPECT_EQ(errors[2].msg, "handshake error [not completed in time]");
    for (const asock::ErrorInfo& error : errors) {
        EXPECT_EQ(error.level, asock::EnumErrorLevel::LEVEL_WARNING);
        EXPECT_EQ(error.connection_id, 0u);
        EXPECT_EQ(error.client_address.find("127.0.0.1:"), 0u) << error.client_address;
    }
}

// Every new connection has its own handshake, and the certificate is verified again.
TEST_F(TlsSocketTest, AutoReconnect) {
    EchoServer echo;
    Run(echo);
    Client peer;
    std::atomic<int> connected_cnt{0};
    peer.client.SetCbOnConnectedToServer([&] {
        EXPECT_TRUE(peer.client.SendToServer("login", 5));
        connected_cnt++;
    });
    ASSERT_TRUE(peer.client.SetAutoReconnect(10, 50));
    ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()))
        << peer.client.GetLastErrMsg();
    EXPECT_TRUE(WaitFor([&] { return peer.recv_cnt == 1; }));

    echo.server.StopServer();
    ASSERT_TRUE(echo.server.RunTlsServer(LOCAL_IP, port_, ServerOptions("expired")))
        << echo.server.GetLastErrMsg();
    EXPECT_TRUE(WaitFor([&] {
        return peer.client.GetLastErrMsg().find("expired") != std::string::npos;
    })) << peer.client.GetLastErrMsg();
    EXPECT_FALSE(peer.client.IsConnected());
    EXPECT_FALSE(peer.client.SendToServer("lost", 4));
    EXPECT_EQ(connected_cnt, 1);
    EXPECT_EQ(echo.connected_cnt, 1);

    echo.server.StopServer();
    ASSERT_TRUE(echo.server.RunTlsServer(LOCAL_IP, port_, ServerOptions("cert")))
        << echo.server.GetLastErrMsg();
    EXPECT_TRUE(WaitFor([&] { return peer.client.IsConnected(); }));
    EXPECT_TRUE(peer.client.SendToServer("hello", 5));
    EXPECT_TRUE(WaitFor([&] { return peer.recv_cnt == 3; }));
    peer.client.Disconnect();
    EXPECT_EQ(connected_cnt, 2);
    EXPECT_EQ(peer.received, (std::vector<std::string>{"login", "login", "hello"}));
}

TEST_F(TlsSocketTest, DisconnectDuringTheHandshakeOfReconnecting) {
    EchoServer echo;
    Run(echo);
    Client peer;
    ASSERT_TRUE(peer.client.SetAutoReconnect(1, 1));
    ASSERT_TRUE(peer.client.InitTlsClient(LOCAL_IP, port_, ClientOptions(), 60))
        << peer.client.GetLastErrMsg();
    echo.server.StopServer();
    ASSERT_TRUE(WaitFor([&] { return peer.is_disconnected.load(); }));
    SilentListener listener(port_);
    const asock::SOCKET_T sock = listener.Accept(); // the client waits for the handshake now
    const auto start = std::chrono::steady_clock::now();
    peer.client.Disconnect();
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
    CloseSocket(sock);
}

TEST_F(TlsSocketTest, PlainClientIsDisconnected) {
    EchoServer echo;
    Run(echo);
    std::atomic<bool> is_disconnected{false};
    asock::ASockTcpClient plain;
    plain.SetCbOnRecvedCompletePacket([](asock::Context*, const char*, size_t) { return true; });
    plain.SetCbOnDisconnectedFromServer([&] { is_disconnected = true; });
    ASSERT_TRUE(plain.InitTcpClient(LOCAL_IP, port_));
    ASSERT_TRUE(plain.SendToServer("hello", 5));
    EXPECT_TRUE(WaitFor([&] { return is_disconnected.load(); }));
    plain.Disconnect();
    EXPECT_TRUE(IsServing());
    EXPECT_TRUE(WaitFor([&] { return echo.disconnected_cnt == 1; }));
    EXPECT_EQ(echo.connected_cnt, 1); // only the one of IsServing()
    EXPECT_EQ(echo.recv_cnt, 1);
}

TEST_F(TlsSocketTest, PlainServerIsRefused) {
    const unsigned short port = FreePort();
    asock::ASockTcpServer plain;
    plain.SetCbOnRecvedCompletePacket([](asock::Context*, const char*, size_t) { return true; });
    ASSERT_TRUE(plain.RunTcpServer(LOCAL_IP, port));
    asock::ASockTlsClient client;
    EXPECT_FALSE(client.InitTlsClient(LOCAL_IP, port, ClientOptions(), 3));
    plain.StopServer();
}

////////////////////////////////////////////////////////////////////////////////
TEST_F(TlsSocketTest, ServerHandshakeTimeout) {
    EchoServer echo;
    Run(echo, 1);
    Client completed; // must not be affected
    ASSERT_TRUE(completed.client.InitTlsClient(LOCAL_IP, port_, ClientOptions()));
    std::atomic<int> disconnected_cnt{0};
    asock::ASockTcpClient silent[3]; // connect and send nothing
    const auto start = std::chrono::steady_clock::now();
    for (asock::ASockTcpClient& client : silent) {
        client.SetCbOnDisconnectedFromServer([&] { disconnected_cnt++; });
        ASSERT_TRUE(client.InitTcpClient(LOCAL_IP, port_));
    }
    EXPECT_TRUE(WaitFor([&] { return disconnected_cnt == 3; }, 5000));
    EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(900));
    for (asock::ASockTcpClient& client : silent) {
        client.Disconnect();
    }
    EXPECT_EQ(echo.connected_cnt, 1);
    EXPECT_EQ(echo.disconnected_cnt, 0);
    EXPECT_TRUE(completed.client.IsConnected());
    completed.client.SendToServer("hi", 2);
    EXPECT_TRUE(WaitFor([&] { return completed.recv_cnt == 1; }));
    completed.client.Disconnect();
}

TEST_F(TlsSocketTest, ClientHandshakeTimeout) {
    SilentListener listener;
    asock::ASockTlsClient client;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(client.InitTlsClient(LOCAL_IP, listener.port, ClientOptions(), 1));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_GE(elapsed, std::chrono::milliseconds(900));
    EXPECT_LT(elapsed, std::chrono::seconds(4));
    EXPECT_NE(client.GetLastErrMsg().find("timeout"), std::string::npos);
}

TEST_F(TlsSocketTest, StopServerDuringHandshake) {
    EchoServer echo;
    for (int i = 0; i < 5; i++) {
        Run(echo);
        asock::ASockTcpClient silent;
        ASSERT_TRUE(silent.InitTcpClient(LOCAL_IP, port_));
        std::atomic<bool> is_stopping{false};
        std::thread connector([&] {
            while (!is_stopping) {
                asock::ASockTlsClient client;
                client.InitTlsClient(LOCAL_IP, port_, ClientOptions(), 2);
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        echo.server.StopServer();
        is_stopping = true;
        connector.join();
        silent.Disconnect();
    }
    Run(echo);
    EXPECT_TRUE(IsServing());
}

TEST_F(TlsSocketTest, ServerReportsInvalidOptions) {
    EchoServer echo;
    const unsigned short port = FreePort();
    EXPECT_FALSE(echo.server.RunTlsServer(LOCAL_IP, port, ServerOptions("missing")));
    EXPECT_NE(echo.server.GetLastErrMsg().find("missing"), std::string::npos);
    EXPECT_FALSE(echo.server.IsServerRunning());
    asock::TlsServerOptions options = ServerOptions();
    options.handshake_timeout_secs = 0;
    EXPECT_FALSE(echo.server.RunTlsServer(LOCAL_IP, port, options));
    Run(echo);
    EXPECT_FALSE(echo.server.RunTlsServer(LOCAL_IP, port, ServerOptions())); // already running
    EXPECT_TRUE(IsServing());
}

// The callbacks run one after another. They must not block each other.
TEST_F(TlsSocketTest, OneServerThread) {
    EchoServer echo;
    ASSERT_TRUE(echo.server.SetServerThreadCount(1));
    Run(echo);
    std::vector<std::thread> threads;
    std::atomic<int> ok_cnt{0};
    for (int i = 0; i < 8; i++) {
        threads.emplace_back([&] { ok_cnt += IsServing() ? 1 : 0; });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(ok_cnt, 8);
}
