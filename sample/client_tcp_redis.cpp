#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include "asock/asock_tcp_client.hpp"

// A small client for Redis : it shows how to use the raw mode.
// The protocol : https://redis.io/docs/latest/develop/reference/protocol-spec/

///////////////////////////////////////////////////////////////////////////////
class Client : public asock::ASockTcpClient {
  public:
    Client() {
        SetRawMode(true); // the server does not know the header of asock
    }
    // The replies arrive in the order of the commands.
    bool SendCommand(const std::vector<std::string>& words) {
        std::string command = "*" + std::to_string(words.size()) + "\r\n";
        for (const std::string& word : words) {
            command += "$" + std::to_string(word.length()) + "\r\n" + word + "\r\n";
        }
        waiting_cnt_++;
        return SendToServer(command.data(), command.length());
    }
    // How many replies did not arrive yet?
    int GetWaitingCount() const {
        return waiting_cnt_;
    }
  private:
    std::atomic<int> waiting_cnt_ {0};

    // data_ptr : everything that arrived and was not used yet.
    // returns the length of the first reply, or 0 if it is not complete.
    size_t OnRecvedRawData(asock::Context* , const char* const data_ptr, size_t len) override {
        std::string text;
        size_t reply_len = 0;
        if (!ParseReply(data_ptr, len, 0, &reply_len, &text)) {
            std::cerr << "invalid reply : is this a redis server?\n";
            Disconnect();
            return len;
        }
        if (reply_len > 0) {
            std::cout << text;
            waiting_cnt_--;
        }
        return reply_len;
    }
    void OnDisconnectedFromServer() override {
        std::cout << "server disconnected\n";
    }

    // reply_len : the length of the reply, 0 if it is not complete
    // returns false if this is not a valid reply
    static bool ParseReply(const char* data, size_t len, int depth, size_t* reply_len,
                           std::string* text) {
        *reply_len = 0;
        if (len == 0) {
            return true;
        }
        if (std::strchr("+-:$*", data[0]) == nullptr || data[0] == '\0' || depth > 10) {
            return false;
        }
        const char* const line_end = static_cast<const char*>(std::memchr(data, '\n', len));
        if (line_end == nullptr) {
            return true;
        }
        if (line_end - data < 2 || line_end[-1] != '\r') {
            return false;
        }
        const std::string line(data + 1, line_end - 1);
        size_t used_len = line_end + 1 - data;
        const std::string indent(depth * 2, ' ');
        if (data[0] == '+' || data[0] == '-' || data[0] == ':') {
            *text += indent + (data[0] == '-' ? "(error) " : "") + line + "\n";
            *reply_len = used_len;
            return true;
        }

        // $5 : 5 bytes follow.  *3 : 3 replies follow.  -1 : there is no value
        const long count = std::strtol(line.c_str(), nullptr, 10);
        if (line.empty() || line.length() > 9 || count < -1) {
            return false;
        }
        if (count == -1) {
            *text += indent + "(nil)\n";
        } else if (data[0] == '$') {
            const size_t value_len = static_cast<size_t>(count);
            if (len < used_len + value_len + 2) {
                return true;
            }
            *text += indent + "\"" + std::string(data + used_len, value_len) + "\"\n";
            used_len += value_len + 2;
        } else {
            *text += indent + "(" + line + " elements)\n";
            for (long i = 0; i < count; i++) {
                size_t element_len = 0;
                if (!ParseReply(data + used_len, len - used_len, depth + 1, &element_len, text)) {
                    return false;
                }
                if (element_len == 0) {
                    return true;
                }
                used_len += element_len;
            }
        }
        *reply_len = used_len;
        return true;
    }
};

///////////////////////////////////////////////////////////////////////////////
int main(int argc, char* argv[]) {
    const char* const ip = argc > 1 ? argv[1] : "127.0.0.1";
    const int port       = argc > 2 ? std::atoi(argv[2]) : 6379;
    Client client;
    if(!client.InitTcpClient(ip, static_cast<unsigned short>(port))) {
        std::cerr << client.GetLastErrMsg() <<"\n";
        exit(EXIT_FAILURE);
    }
    std::cout << "client started, for example : SET name asock" << "\n";
    std::string line;
    while( getline(std::cin, line) && client.IsConnected() ) {
        std::istringstream stream(line);
        std::vector<std::string> words;
        std::string word;
        while (stream >> word) {
            words.push_back(word);
        }
        if(words.empty()) {
            continue;
        }
        if(! client.SendCommand(words) ) {
            std::cerr << client.GetLastErrMsg() <<"\n";
            exit(EXIT_FAILURE);
        }
    } //while
    while( client.IsConnected() && client.GetWaitingCount() > 0 ) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    client.Disconnect();
    std::cout << "client exit...\n";
    exit(EXIT_SUCCESS);
}
