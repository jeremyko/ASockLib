// asock is header only : each macro that it defines is defined in the program of the
// user too. That is why the names of its macros must start with ASOCK_.
//
// Up to version 2.4.0 the names used here were macros of asock. If one of them comes
// back, this file does not compile.

#include <sstream>
#include <gtest/gtest.h>

// Macros of the user, defined before asock is included. LOG has the form of glog.
std::ostringstream& UserLog(const char* severity);
#define LOG(severity) UserLog(#severity)
#define DEBUG_PRINT 1

#define ASOCK_CHECK_SENDDATA 1 // the same as in regression_test.cpp
#include "asock/asock_tcp_client.hpp"
#include "asock/asock_tcp_server.hpp"
#include "asock/asock_udp_client.hpp"
#include "asock/asock_udp_server.hpp"
#include "asock/asock_ipc_client.hpp"
#include "asock/asock_ipc_server.hpp"
#include "asock/asock_websocket_server.hpp"

std::ostringstream& UserLog(const char* severity) {
    static std::ostringstream user_log;
    user_log << severity << ": ";
    return user_log;
}

namespace {

// Other names of the user, defined after asock is included.
const int HEADER_SIZE = 16;
enum Color { COLOR_RED, COLOR_GREEN, COLOR_BLUE, COLOR_RESET };
struct Logger {
    int LOG_WHERE;
    int ELOG(int value) { return value; }
    int DBG_LOG(int value) { return value; }
    int DBG_ELOG(int value) { return value; }
    int DBG_RED_LOG(int value) { return value; }
    int DBG_BLUE_LOG(int value) { return value; }
    int DBG_GREEN_LOG(int value) { return value; }
};

#define TO_STRING(...) "" #__VA_ARGS__ // "" : msvc makes no string of an empty argument
#define EXPAND_TO_STRING(...) TO_STRING(__VA_ARGS__)

TEST(MacroTest, UserLogMacroIsKept) {
    LOG(INFO) << "hello";
    EXPECT_EQ(UserLog("END").str(), "INFO: helloEND: ");
}

TEST(MacroTest, UserNamesAreKept) {
    Logger logger;
    logger.LOG_WHERE = 1;
    EXPECT_EQ(logger.LOG_WHERE, 1);
    EXPECT_EQ(logger.ELOG(2), 2);
    EXPECT_EQ(logger.DBG_LOG(3), 3);
    EXPECT_EQ(logger.DBG_ELOG(4), 4);
    EXPECT_EQ(logger.DBG_RED_LOG(5), 5);
    EXPECT_EQ(logger.DBG_BLUE_LOG(6), 6);
    EXPECT_EQ(logger.DBG_GREEN_LOG(7), 7);
    EXPECT_EQ(HEADER_SIZE, 16);
    EXPECT_EQ(COLOR_RED + COLOR_GREEN + COLOR_BLUE + COLOR_RESET, 0 + 1 + 2 + 3);
    EXPECT_EQ(asock::ASOCK_HEADER_SIZE, 4u);
}

#ifndef ASOCK_DEBUG_PRINT
// The DEBUG_PRINT of the user must not turn on the debug messages of asock.
TEST(MacroTest, UserDebugPrintIsIgnored) {
    EXPECT_STREQ(EXPAND_TO_STRING(ASOCK_DBG_LOG("text")), "");
}
#endif

} // namespace
