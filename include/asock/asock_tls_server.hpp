#ifndef ASOCKTLSSERVER_HPP
#define ASOCKTLSSERVER_HPP

#include "asock_tcp_server.hpp"
#include "internal/asock_tls_openssl.hpp"

namespace asock {
////////////////////////////////////////////////////////////////////////////////
// A TCP server that encrypts everything. Needs OpenSSL 3.0 or later.
// OnClientConnected() is invoked after the TLS handshake is completed. The callbacks are
// never invoked for a client that does not complete it.
class ASockTlsServer: public ASockTcpServer {
public :
    // In case of inheritance usage, call StopServer() before your object is destroyed.
    virtual ~ASockTlsServer() {
        StopServer(); // the threads use the members of this class
    }
    //-------------------------------------------------------------------------
    // See RunTcpServer() of ASockTcpServer for max_data_len.
    // Returns false if the certificate or the private key is not usable, too.
    // The files are read only here : run the server again to use a new certificate.
    bool  RunTlsServer(const char* bind_ip, int bind_port,
                       const TlsServerOptions& options,
                       size_t max_data_len=asock::DEFAULT_BUFFER_SIZE,
                       size_t max_event=asock::DEFAULT_MAX_EVENT) {
        if(IsServerRunning()) {
            err_msg_ = "error [server is already running]";
            return false;
        }
        if(options.handshake_timeout_secs <= 0) {
            err_msg_ = "tls error [handshake_timeout_secs is invalid]";
            return false;
        }
        tls_options_ = options;
        return RunTcpServer(bind_ip, bind_port, max_data_len, max_event);
    }

private :
    using ASockTcpServer::RunTcpServer; // use RunTlsServer()

    TlsServerOptions tls_options_;
    std::unique_ptr<OpenSslContext> tls_context_;

    //-------------------------------------------------------------------------
    bool InitTls() override {
        tls_handshake_timeout_secs_ = tls_options_.handshake_timeout_secs;
        tls_context_.reset(new OpenSslContext());
        if(!tls_context_->InitServer(tls_options_)) {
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
};
} //namespace
#endif
