#ifndef ASOCKTLSSERVER_HPP
#define ASOCKTLSSERVER_HPP

#include "asock_tcp_server.hpp"
#include "internal/asock_tls_openssl.hpp"

namespace asock {
////////////////////////////////////////////////////////////////////////////////
/// A TCP server that encrypts everything. Needs OpenSSL 3.0 or later.
/// OnClientConnected() is invoked after the TLS handshake is completed. The callbacks are
/// never invoked for a client that does not complete it.
class ASockTlsServer: public ASockTcpServer {
public :
    /// Stops the server.
    /// In case of inheritance usage, call StopServer() before your object is destroyed : your
    /// overrides are already gone when this is executed.
    virtual ~ASockTlsServer() {
        StopServer(); // the threads use the members of this class
    }
    //-------------------------------------------------------------------------
    /// Starts the server like ASockTcpServer::RunTcpServer(), see there for the other parameters.
    /// Returns false if the certificate or the private key is not usable, too.
    /// The files are read only here : run the server again to use a new certificate.
    /// @param bind_ip       IPv4 or IPv6 address, for example "127.0.0.1" or "::1".
    ///        "0.0.0.0" : all interfaces, IPv4 only. "::" : all interfaces, IPv6 and IPv4
    /// @param bind_port     port to listen on
    /// @param options       the certificate of the server
    /// @param max_data_len  initial size of the receive buffer of each connection, including
    ///        the 4 byte header
    /// @param max_event     Linux, macOS : how many events a server thread takes from the
    ///        system at once. Windows : how many connections are prepared in advance.
    ///        This does not limit the number of clients.
    /// @return false if it is already running or can not be started, see GetLastErrMsg()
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
    /// @cond INTERNAL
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
    /// @endcond
};
} //namespace
#endif
