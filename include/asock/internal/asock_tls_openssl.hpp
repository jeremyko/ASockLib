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

#ifndef ASOCKTLSOPENSSL_HPP
#define ASOCKTLSOPENSSL_HPP

#include <memory>
#include <string>
#include <vector>
#include "asock_comm.hpp"
#ifdef WIN32
#include <wincrypt.h> // must be included before OpenSSL
#pragma comment(lib, "crypt32.lib")
#endif
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#if OPENSSL_VERSION_NUMBER < 0x30000000L
#error "asock needs OpenSSL 3.0 or later"
#endif

namespace asock {

/// See ASockTlsServer::RunTlsServer().
typedef struct _TLS_SERVER_OPTIONS_ {
    /// PEM file : the certificate of the server first, then the intermediate ones.
    /// (certbot : fullchain.pem)
    std::string cert_file;
    /// PEM file : the private key of the certificate, without a passphrase.
    std::string key_file;
    /// A client that does not complete the handshake within this time is disconnected.
    int handshake_timeout_secs {10};
} TlsServerOptions;

/// See ASockTlsClient::InitTlsClient().
typedef struct _TLS_CLIENT_OPTIONS_ {
    /// PEM file : the CA certificates to trust, instead of the ones that the system trusts.
    /// Empty : the ones that the system trusts.
    std::string ca_file;
    /// The host name or ip address that the certificate of the server must contain.
    /// Empty : the one that is given to InitTlsClient().
    std::string server_name;
    /// false : anyone can pretend to be the server. Only for tests.
    bool is_verify_server {true};
} TlsClientOptions;
/// @cond INTERNAL

//-----------------------------------------------------------------------------
// The errors of OpenSSL in this thread. They are removed from its queue.
inline std::string TakeOpenSslErrors() {
    std::string msg;
    unsigned long err = 0;
    while ((err = ERR_get_error()) != 0) {
        char text[256];
        ERR_error_string_n(err, text, sizeof(text));
        msg += (msg.empty() ? "" : ", ") + std::string(text);
    }
    return msg.empty() ? "unknown" : msg;
}

//-----------------------------------------------------------------------------
// The TLS part of one connection. See TlsSession for what the functions do.
// OpenSSL gets two memory BIOs instead of the socket : it reads the data of the peer from one,
// and writes the data for the peer to the other one.
class OpenSslSession : public TlsSession {
public :
    // Takes the ownership of ssl.
    explicit OpenSslSession(SSL* ssl) : ssl_(ssl) {}
    ~OpenSslSession() override {
        SSL_free(ssl_); // the BIOs too
    }
    OpenSslSession(const OpenSslSession&) = delete;
    OpenSslSession& operator=(const OpenSslSession&) = delete;

    //-------------------------------------------------------------------------
    EnumTlsResult Handshake() override {
        ERR_clear_error();
        const int result = SSL_do_handshake(ssl_);
        return result == 1 ? EnumTlsResult::TLS_OK : HandleError(result, "tls handshake");
    }

    //-------------------------------------------------------------------------
    bool PutEncrypted(const char* data, size_t len) override {
        return Put(SSL_get_rbio(ssl_), data, len);
    }

    //-------------------------------------------------------------------------
    EnumTlsResult Decrypt(char* buffer, size_t buffer_len, size_t* decrypted_len) override {
        *decrypted_len = 0;
        ERR_clear_error();
        const int result = SSL_read_ex(ssl_, buffer, buffer_len, decrypted_len);
        return result == 1 ? EnumTlsResult::TLS_OK : HandleError(result, "tls recv");
    }

    //-------------------------------------------------------------------------
    bool Encrypt(const char* data, size_t len) override {
        if (len == 0) {
            return true;
        }
        size_t written_len = 0;
        ERR_clear_error();
        // The memory BIO takes everything : no partial write.
        const int result = SSL_write_ex(ssl_, data, len, &written_len);
        if (result != 1) {
            HandleError(result, "tls send");
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    bool TakeEncrypted(std::vector<char>* encrypted) override {
        BIO* bio = SSL_get_wbio(ssl_);
        const size_t len = BIO_ctrl_pending(bio);
        if (len == 0) {
            return true;
        }
        const size_t former_len = encrypted->size();
        encrypted->resize(former_len + len);
        size_t read_len = 0;
        if (BIO_read_ex(bio, encrypted->data() + former_len, len, &read_len) != 1 ||
            read_len != len) {
            encrypted->resize(former_len);
            err_msg_ = "tls error [memory BIO read]";
            return false;
        }
        if (len > MAX_BIO_LEN) {
            // The BIO would keep the memory of a big packet until the connection is closed.
            BIO* new_bio = BIO_new(BIO_s_mem());
            if (new_bio != nullptr) {
                SSL_set0_wbio(ssl_, new_bio);
            }
        }
        return true;
    }

    //-------------------------------------------------------------------------
    void Close() override {
        if (is_failed_ || !SSL_is_init_finished(ssl_)) {
            return; // OpenSSL does not allow it
        }
        ERR_clear_error();
        SSL_shutdown(ssl_); // does not wait for the answer of the peer
        ERR_clear_error();
    }

    //-------------------------------------------------------------------------
    std::string GetErrMsg() const override {
        return err_msg_;
    }

private :
    // If more than this was taken at once, the memory of the BIO is released.
    static const size_t MAX_BIO_LEN = 128 * 1024;
    SSL*        ssl_;
    bool        is_failed_ {false}; // SSL_shutdown() is not allowed any more
    std::string err_msg_;

    //-------------------------------------------------------------------------
    // Appends data to a memory BIO.
    bool Put(BIO* bio, const char* data, size_t len) {
        size_t written_len = 0;
        if (len > 0 && (BIO_write_ex(bio, data, len, &written_len) != 1 || written_len != len)) {
            err_msg_ = "tls error [memory BIO write]";
            return false;
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // Finds out why an OpenSSL function did not succeed. result : what that function returned.
    // Sets err_msg_ only if it is a real error. what : the beginning of that message.
    EnumTlsResult HandleError(int result, const char* what) {
        const int err = SSL_get_error(ssl_, result);
        if (err == SSL_ERROR_WANT_READ) {
            return EnumTlsResult::TLS_NEED_MORE;
        }
        if (err == SSL_ERROR_ZERO_RETURN) {
            return EnumTlsResult::TLS_CLOSED;
        }
        is_failed_ = true;
        err_msg_ = std::string(what) + " error [" + TakeOpenSslErrors();
        const long verify_result = SSL_get_verify_result(ssl_);
        if (verify_result != X509_V_OK) {
            err_msg_ += std::string(", ") + X509_verify_cert_error_string(verify_result);
        }
        err_msg_ += "]";
        return EnumTlsResult::TLS_FAILED;
    }
};

//-----------------------------------------------------------------------------
// The settings that all connections of a server, or of a client, share.
class OpenSslContext {
public :
    OpenSslContext() {}
    ~OpenSslContext() {
        SSL_CTX_free(ssl_ctx_); // sessions that still exist keep it alive
    }
    OpenSslContext(const OpenSslContext&) = delete;
    OpenSslContext& operator=(const OpenSslContext&) = delete;

    //-------------------------------------------------------------------------
    // Loads the certificate and the key. returns false if they are not usable, see GetErrMsg().
    // Can be called again : sessions that already exist keep the former settings.
    bool InitServer(const TlsServerOptions& options) {
        if (!Create(TLS_server_method())) {
            return false;
        }
        is_server_ = true;
        if (SSL_CTX_use_certificate_chain_file(ssl_ctx_, options.cert_file.c_str()) != 1) {
            return Fail("tls certificate error [" + options.cert_file + " : ");
        }
        // This also checks that the key belongs to the certificate.
        if (SSL_CTX_use_PrivateKey_file(ssl_ctx_, options.key_file.c_str(),
                                        SSL_FILETYPE_PEM) != 1) {
            return Fail("tls private key error [" + options.key_file + " : ");
        }
        // asock clients never resume a session.
        SSL_CTX_set_session_cache_mode(ssl_ctx_, SSL_SESS_CACHE_OFF);
        SSL_CTX_set_options(ssl_ctx_, SSL_OP_NO_TICKET);
        SSL_CTX_set_num_tickets(ssl_ctx_, 0);
        return true;
    }

    //-------------------------------------------------------------------------
    // Loads the CA certificates to trust. returns false if it failed, see GetErrMsg().
    // Nothing is loaded if is_verify_server is false.
    bool InitClient(const TlsClientOptions& options) {
        if (options.is_verify_server && options.server_name.empty()) {
            err_msg_ = "tls error [server_name is empty]";
            return false;
        }
        if (!Create(TLS_client_method())) {
            return false;
        }
        is_server_ = false;
        server_name_ = options.server_name;
        if (!options.is_verify_server) {
            SSL_CTX_set_verify(ssl_ctx_, SSL_VERIFY_NONE, nullptr);
            return true;
        }
        SSL_CTX_set_verify(ssl_ctx_, SSL_VERIFY_PEER, nullptr);
        const int result = options.ca_file.empty() ?
            LoadSystemCa() :
            SSL_CTX_load_verify_file(ssl_ctx_, options.ca_file.c_str());
        if (result != 1) {
            return Fail("tls ca error [" + options.ca_file + " : ");
        }
        return true;
    }

    //-------------------------------------------------------------------------
    // Can be called by several threads at once. nullptr : see err_msg.
    std::unique_ptr<TlsSession> CreateSession(std::string* err_msg) const {
        ERR_clear_error();
        SSL* ssl = ssl_ctx_ != nullptr ? SSL_new(ssl_ctx_) : nullptr;
        BIO* read_bio = BIO_new(BIO_s_mem());
        BIO* write_bio = BIO_new(BIO_s_mem());
        if (ssl == nullptr || read_bio == nullptr || write_bio == nullptr) {
            *err_msg = "tls session error [" + TakeOpenSslErrors() + "]";
            BIO_free(read_bio);
            BIO_free(write_bio);
            SSL_free(ssl);
            return nullptr;
        }
        SSL_set_bio(ssl, read_bio, write_bio); // ssl owns them now
        std::unique_ptr<TlsSession> session(new OpenSslSession(ssl));
        if (is_server_) {
            SSL_set_accept_state(ssl);
        } else {
            SSL_set_connect_state(ssl);
            if (!SetServerName(ssl)) {
                *err_msg = "tls server name error [" + server_name_ + " : " +
                           TakeOpenSslErrors() + "]";
                return nullptr;
            }
        }
        return session;
    }

    //-------------------------------------------------------------------------
    // The reason why InitServer() or InitClient() failed.
    std::string GetErrMsg() const {
        return err_msg_;
    }

private :
    SSL_CTX*    ssl_ctx_ {nullptr}; // nullptr : not initialized, or it failed
    bool        is_server_ {false};
    std::string server_name_; // client only
    std::string err_msg_;

    //-------------------------------------------------------------------------
    // The settings that servers and clients have in common.
    bool Create(const SSL_METHOD* method) {
        ERR_clear_error();
        SSL_CTX_free(ssl_ctx_);
        ssl_ctx_ = SSL_CTX_new(method);
        if (ssl_ctx_ == nullptr ||
            SSL_CTX_set_min_proto_version(ssl_ctx_, TLS1_2_VERSION) != 1) {
            return Fail("tls error [");
        }
        SSL_CTX_set_options(ssl_ctx_, SSL_OP_NO_RENEGOTIATION);
        // Idle connections need less memory.
        SSL_CTX_set_mode(ssl_ctx_, SSL_MODE_RELEASE_BUFFERS);
        // Otherwise OpenSSL waits for a passphrase on the terminal.
        SSL_CTX_set_default_passwd_cb(ssl_ctx_, NoPassphrase);
        return true;
    }

    //-------------------------------------------------------------------------
    // returns 1 if ok, like OpenSSL
    // Trusts the CA certificates that the system trusts.
    int LoadSystemCa() {
#ifdef WIN32
        // OpenSSL does not know the certificates of windows.
        HCERTSTORE system_store = CertOpenSystemStoreA(0, "ROOT");
        if (system_store == NULL) {
            return 0;
        }
        X509_STORE* store = SSL_CTX_get_cert_store(ssl_ctx_);
        PCCERT_CONTEXT found = NULL;
        while ((found = CertEnumCertificatesInStore(system_store, found)) != NULL) {
            const unsigned char* data = found->pbCertEncoded;
            X509* cert = d2i_X509(nullptr, &data, (long)found->cbCertEncoded);
            if (cert != nullptr) {
                X509_STORE_add_cert(store, cert);
                X509_free(cert);
            }
        }
        CertCloseStore(system_store, 0);
        ERR_clear_error(); // unusable certificates are skipped
        return 1;
#else
        return SSL_CTX_set_default_verify_paths(ssl_ctx_);
#endif
    }

    //-------------------------------------------------------------------------
    // OpenSSL calls this if the private key has a passphrase. -1 : there is none -> error
    static int NoPassphrase(char*, int, int, void*) {
        return -1;
    }

    //-------------------------------------------------------------------------
    // Sets the error message and releases the context. Always returns false.
    // what : the beginning of the message, "[" must be open
    bool Fail(const std::string& what) {
        err_msg_ = what + TakeOpenSslErrors() + "]";
        SSL_CTX_free(ssl_ctx_);
        ssl_ctx_ = nullptr;
        return false;
    }

    //-------------------------------------------------------------------------
    // The name that the certificate must contain. It is also sent to the server, which
    // may have several certificates.
    // returns false if OpenSSL does not accept the name.
    bool SetServerName(SSL* ssl) const {
        if (server_name_.empty()) {
            return true; // not verified
        }
        if (X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), server_name_.c_str()) == 1) {
            return true; // an ip address is not sent
        }
        ERR_clear_error();
        SSL_set_hostflags(ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        return X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), server_name_.c_str(), 0) == 1 &&
               SSL_set_tlsext_host_name(ssl, server_name_.c_str()) == 1;
    }
};
/// @endcond
} //namespace asock
#endif
