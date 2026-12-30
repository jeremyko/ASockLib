#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <csignal>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include "asock/asock_tcp_server.hpp"

// A small HTTP server : it shows how to use the raw mode, it is not a complete web server.

volatile std::sig_atomic_t is_stop_requested = 0;
void SigIntHandler(int) { is_stop_requested = 1; }

const size_t MAX_REQUEST_LEN = 1024 * 1024; // header and body

///////////////////////////////////////////////////////////////////////////////
class Server : public asock::ASockTcpServer {
  public:
    Server() {
        SetRawMode(true); // the clients do not know the header of asock
        SetMaxPacketLen(MAX_REQUEST_LEN);
    }
  private:
    // One for each connection, see Context::user_data
    struct Connection {
        int request_cnt {0};
    };

    void OnClientConnected(asock::Context* context_ptr) override {
        context_ptr->user_data = std::make_shared<Connection>();
    }

    // data_ptr : everything that arrived and was not used yet.
    // returns the length of the first request, or 0 if it is not complete.
    size_t OnRecvedRawData(asock::Context* context_ptr, const char* const data_ptr,
                           size_t len) override {
        static const char HEAD_END[] = "\r\n\r\n";
        const char* const data_end = data_ptr + len;
        const char* const head_end = std::search(data_ptr, data_end, HEAD_END, HEAD_END + 4);
        if (head_end == data_end) {
            return 0;
        }
        const std::string head(data_ptr, head_end + 2); // every line ends with \r\n
        const size_t head_len = head_end + 4 - data_ptr;

        // GET /index.html HTTP/1.1
        const std::string request_line = head.substr(0, head.find("\r\n"));
        const size_t method_end = request_line.find(' ');
        const size_t path_end   = request_line.rfind(' ');
        if (method_end == path_end) { // also if there is no space
            return Refuse(context_ptr, "400 Bad Request", len);
        }
        const std::string method  = request_line.substr(0, method_end);
        const std::string path    = request_line.substr(method_end + 1, path_end - method_end - 1);
        const std::string version = request_line.substr(path_end + 1);

        if (!GetHeader(head, "Transfer-Encoding").empty()) {
            return Refuse(context_ptr, "501 Not Implemented", len);
        }
        size_t body_len = 0;
        const std::string content_length = GetHeader(head, "Content-Length");
        if (!content_length.empty()) {
            if (content_length.length() > 9 ||
                content_length.find_first_not_of("0123456789") != std::string::npos) {
                return Refuse(context_ptr, "400 Bad Request", len);
            }
            body_len = std::strtoul(content_length.c_str(), nullptr, 10);
        }
        if (head_len + body_len > MAX_REQUEST_LEN) {
            return Refuse(context_ptr, "413 Content Too Large", len);
        }
        if (len < head_len + body_len) {
            return 0; // the rest of the body follows
        }

        // The request is complete.
        const bool is_close = version != "HTTP/1.1" ||
                              ToLower(GetHeader(head, "Connection")) == "close";
        Connection* connection = static_cast<Connection*>(context_ptr->user_data.get());
        connection->request_cnt++;
        std::cout << method << " " << path << "\n";
        if (method == "GET" && path == "/") {
            Answer(context_ptr, "200 OK", "Hello from asock. This is request " +
                   std::to_string(connection->request_cnt) + " of this connection.\n", is_close);
        } else if (method == "POST" && path == "/echo") {
            Answer(context_ptr, "200 OK", std::string(data_ptr + head_len, body_len), is_close);
        } else {
            Answer(context_ptr, "404 Not Found", "not found\n", is_close);
        }
        return head_len + body_len;
    }

    // Header and body are sent at once : sent one by one, the second one may be delayed.
    void Answer(asock::Context* context_ptr, const std::string& status, const std::string& body,
                bool is_close) {
        const std::string answer = "HTTP/1.1 " + status + "\r\n"
                                   "Content-Type: text/plain\r\n"
                                   "Content-Length: " + std::to_string(body.length()) + "\r\n" +
                                   (is_close ? "Connection: close\r\n" : "") +
                                   "\r\n" + body;
        if(! SendData(context_ptr, answer.data(), answer.length()) ) {
            std::cerr << GetLastErrMsg() <<"\n";
            DisconnectById(context_ptr->connection_id); // the client receives too slowly
            return;
        }
        if (is_close) {
            DisconnectAfterSendById(context_ptr->connection_id);
        }
    }

    // It is not known where the next request begins : use everything, and close the connection.
    size_t Refuse(asock::Context* context_ptr, const std::string& status, size_t len) {
        Answer(context_ptr, status, status + "\n", true);
        return len;
    }

    static std::string ToLower(std::string text) {
        for (char& ch : text) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        return text;
    }

    // returns the value of this header, empty if there is none
    static std::string GetHeader(const std::string& head, const std::string& name) {
        const std::string wanted = ToLower(name);
        size_t pos = head.find("\r\n") + 2; // behind the request line
        while (pos < head.length()) {
            const size_t line_end = head.find("\r\n", pos);
            const size_t colon = head.find(':', pos);
            if (colon < line_end && ToLower(head.substr(pos, colon - pos)) == wanted) {
                const size_t first = head.find_first_not_of(" \t", colon + 1);
                const size_t last  = head.find_last_not_of(" \t", line_end - 1);
                return first < line_end ? head.substr(first, last - first + 1) : "";
            }
            pos = line_end + 2;
        }
        return "";
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int , char* []) {
    std::signal(SIGINT,SigIntHandler);
    Server server;
    if(!server.RunTcpServer("127.0.0.1", 9990 )) {
        std::cerr << server.GetLastErrMsg() <<"\n";
        exit(EXIT_FAILURE);
    }
    std::cout << "server started : http://127.0.0.1:9990" << "\n";
    while( server.IsServerRunning() && !is_stop_requested ) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.StopServer();
    std::cout << "server exit...\n";
    exit(EXIT_SUCCESS);
}
