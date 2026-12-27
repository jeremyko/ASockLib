// Tests of the encryption without sockets : two sessions are connected by memory.
//
// The certificates are created here when the tests start, and deleted afterwards.
// No private key is kept in the repository.

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <vector>
#include <gtest/gtest.h>
#include "asock/internal/asock_tls_openssl.hpp"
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
        const char* names = "DNS:asock.test,IP:127.0.0.1";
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
