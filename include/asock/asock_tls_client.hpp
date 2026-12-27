#ifndef ASOCKTLSCLIENT_HPP
#define ASOCKTLSCLIENT_HPP

#include "asock_tcp_client.hpp"
#include "internal/asock_tls_openssl.hpp"

namespace asock {
////////////////////////////////////////////////////////////////////////////////
/// A TCP client that encrypts everything. Needs OpenSSL 3.0 or later.
class ASockTlsClient: public ASockTcpClient {
public :
    /// Disconnects from the server.
    /// In case of inheritance usage, call Disconnect() before your object is destroyed : your
    /// overrides are already gone when this is executed.
    virtual ~ASockTlsClient() {
        Disconnect(); // the thread uses the members of this class
    }
    //-------------------------------------------------------------------------
    /// Connects like ASockTcpClient::InitTcpClient(), then performs the TLS handshake.
    /// Returns true after the TLS handshake is completed and the certificate of the server
    /// was verified. There is no fallback to unencrypted data.
    /// @param server_ip             IPv4 address, host names are not resolved
    /// @param server_port           port of the server
    /// @param options               how the server is verified
    /// @param connect_timeout_secs  give up after this time, includes the handshake
    /// @param max_data_len          initial size of the receive buffer, including the 4 byte header
    /// @return true if connected, also if it already was. Otherwise see GetLastErrMsg().
    bool InitTlsClient(const char* server_ip, unsigned short server_port,
                       const TlsClientOptions& options,
                       int connect_timeout_secs=10,
                       size_t max_data_len=asock::DEFAULT_BUFFER_SIZE) {
        if(IsConnected()) {
            return true;
        }
        tls_options_ = options;
        return InitTcpClient(server_ip, server_port, connect_timeout_secs, max_data_len);
    }

private :
    /// @cond INTERNAL
    using ASockTcpClient::InitTcpClient; // use InitTlsClient()

    TlsClientOptions tls_options_;
    std::unique_ptr<OpenSslContext> tls_context_;

    //-------------------------------------------------------------------------
    bool InitTls() override {
        tls_context_.reset(new OpenSslContext());
        if(!tls_context_->InitClient(tls_options_)) {
            err_msg_ = tls_context_->GetErrMsg();
            return false;
        }
        return true;
    }
    bool CreateTlsSession(std::unique_ptr<TlsSession>* tls) override {
        std::string err_msg;
        *tls = tls_context_->CreateSession(&err_msg);
        if(*tls == nullptr) {
            err_msg_ = err_msg;
            return false;
        }
        return true;
    }
    /// @endcond
};
} //namespace
#endif
