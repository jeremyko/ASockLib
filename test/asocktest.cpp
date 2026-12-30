#include <chrono>
#include <cassert>
#include <csignal>
#include <mutex>
#include <gtest/gtest.h>
#include "asock/asock_tcp_client.hpp"
#include "asock/asock_tcp_server.hpp"
#include "asock/asock_ipc_client.hpp"
#include "asock/asock_ipc_server.hpp"
#include "asock/asock_udp_server.hpp"
#include "asock/asock_udp_client.hpp"

#define TEST_IPC_PATH "asock.test.ipc"
#define BUFFER_SIZE 1024
// make buffer insufficient for test
#define INSUFFICIENT_BUFFER_SIZE (4 + 20) // ASOCK_HEADER_SIZE(4) + user_data(20)

////////////////////////////////////////////////////////////////////////////////
template <typename Base>
class Server : public Base {
  public:
    std::string GetCliMsg() {
        std::lock_guard<std::mutex> lock(msg_lock_);
        return cli_msg_;
    }
  private:
    std::mutex msg_lock_; // the callback runs in another thread
    std::string cli_msg_ = "";
    bool OnRecvedCompleteData(asock::Context* ctx_ptr,
                              const char* const data_ptr, size_t len) override {
        char packet[BUFFER_SIZE];
        memcpy(&packet, data_ptr, len);
        packet[len] = '\0';
        {//lock scope
            std::lock_guard<std::mutex> lock(msg_lock_);
            cli_msg_ = packet;
        }
        if (!this->SendData(  ctx_ptr, data_ptr, len)) {
            ASOCK_ELOG("error! "<< this->GetLastErrMsg());
            return false;
        }
        return true;
    }
};

////////////////////////////////////////////////////////////////////////////////
template <typename Base>
class Client : public Base {
  public:
    std::string GetSvrRes() {
        std::lock_guard<std::mutex> lock(msg_lock_);
        return svr_res_;
    }
  private:
    std::mutex msg_lock_; // the callback runs in another thread
    std::string svr_res_ = "";
    bool OnRecvedCompleteData(asock::Context*,
                              const char* const data_ptr, size_t len) override {
        char packet[BUFFER_SIZE];
        memcpy(&packet, data_ptr,len);
        packet[len] = '\0';
        std::lock_guard<std::mutex> lock(msg_lock_);
        svr_res_ = packet;
        return true;
    }
};

////////////////////////////////////////////////////////////////////////////////
// Returns as soon as the client has received something, at the latest after 5 seconds.
template <typename ClientT>
void WaitForAnswer(ClientT& client) {
    for (int waited_ms = 0; waited_ms < 5000 && client.GetSvrRes().empty(); waited_ms += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

///////////////////////////////////////////////////////////////////////////////
TEST(AllTest, SendRecv) {
	std::string test_msg(25, 'x');
	//----------------------------------- buffer test
    Server<asock::ASockTcpServer> serverTcp1;
    Client<asock::ASockTcpClient> clientTcp1;
	EXPECT_TRUE(serverTcp1.RunTcpServer("127.0.0.1", 9990, INSUFFICIENT_BUFFER_SIZE));
	EXPECT_TRUE(clientTcp1.InitTcpClient("127.0.0.1", 9990, 3, INSUFFICIENT_BUFFER_SIZE));
    EXPECT_TRUE(clientTcp1.SendToServer(test_msg.c_str(), test_msg.length()));
	WaitForAnswer(clientTcp1);
	ASOCK_LOG("BUF ==> svr : [" << serverTcp1.GetCliMsg() << " len : " << serverTcp1.GetCliMsg().length()<<"]");
	ASOCK_LOG("    ==> cli : [" << clientTcp1.GetSvrRes() << " len : " << clientTcp1.GetSvrRes().length()<<"]");
    EXPECT_EQ(serverTcp1.GetCliMsg(), test_msg);
    EXPECT_EQ(clientTcp1.GetSvrRes(), test_msg);
	clientTcp1.Disconnect();
	serverTcp1.StopServer();
	//----------------------------------- tcp test
    Server<asock::ASockTcpServer> serverTcp2;
    Client<asock::ASockTcpClient> clientTcp2;
	EXPECT_TRUE(serverTcp2.RunTcpServer("127.0.0.1", 9990));
	EXPECT_TRUE(clientTcp2.InitTcpClient("127.0.0.1", 9990));
	EXPECT_TRUE(clientTcp2.SendToServer(test_msg.c_str(),test_msg.length()));
	WaitForAnswer(clientTcp2);
	ASOCK_LOG( "TCP ==> svr : [" << serverTcp2.GetCliMsg() << " len : " << serverTcp2.GetCliMsg().length() <<"]");
	ASOCK_LOG( "    ==> cli : [" << clientTcp2.GetSvrRes() << " len : " << clientTcp2.GetSvrRes().length() <<"]");
    EXPECT_EQ(serverTcp2.GetCliMsg(), test_msg);
    EXPECT_EQ(clientTcp2.GetSvrRes(), test_msg);
	clientTcp2.Disconnect();
	serverTcp2.StopServer();
	//----------------------------------- udp test
    Server<asock::ASockUdpServer> serverUdp;
    Client<asock::ASockUdpClient> clientUdp;
    EXPECT_TRUE(serverUdp.RunUdpServer("127.0.0.1", 9990, BUFFER_SIZE));
	EXPECT_TRUE(clientUdp.InitUdpClient("127.0.0.1", 9990, BUFFER_SIZE));
	EXPECT_TRUE(clientUdp.SendToServer(test_msg.c_str(), test_msg.length()));
	WaitForAnswer(clientUdp);
	ASOCK_LOG("UDP ==> svr : [" << serverUdp.GetCliMsg() << " len : " << serverUdp.GetCliMsg().length()<<"]");
	ASOCK_LOG("    ==> cli : [" << clientUdp.GetSvrRes() << " len : " << clientUdp.GetSvrRes().length()<<"]");
    EXPECT_EQ(serverUdp.GetCliMsg(), test_msg);
    EXPECT_EQ(clientUdp.GetSvrRes(), test_msg);
	clientUdp.Disconnect();
	serverUdp.StopServer();
    //----------------------------------- ipc test
    Server<asock::ASockIpcServer> serverIpc;
    Client<asock::ASockIpcClient> clientIpc;
    EXPECT_TRUE(serverIpc.RunIpcServer(TEST_IPC_PATH));
	EXPECT_TRUE(clientIpc.InitIpcClient(TEST_IPC_PATH));
    EXPECT_TRUE(clientIpc.SendToServer(test_msg.c_str(), test_msg.length()));
	WaitForAnswer(clientIpc);
	ASOCK_LOG( "IPC ==> svr : [" << serverIpc.GetCliMsg() << " len : "<< serverIpc.GetCliMsg().length() <<"]");
	ASOCK_LOG( "    ==> cli : [" << clientIpc.GetSvrRes() << " len : "<< clientIpc.GetSvrRes().length() <<"]");
    EXPECT_EQ(serverIpc.GetCliMsg(), test_msg);
    EXPECT_EQ(clientIpc.GetSvrRes(), test_msg);
	clientIpc.Disconnect();
	serverIpc.StopServer();
}

