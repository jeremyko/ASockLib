cmake_minimum_required(VERSION 3.14)

project(asocktest)

set(CMAKE_VERBOSE_MAKEFILE true)
set(CMAKE_CXX_STANDARD 17)
if(APPLE)
  add_definitions(-std=c++17)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS 1)


if(WIN32)
  link_libraries(ws2_32 wsock32)
  add_definitions(/wd4819)
elseif(APPLE OR CMAKE_SYSTEM_NAME MATCHES "Linux")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pthread")
  add_definitions(-Wall -Werror -Wextra -Wpedantic)
endif()

find_package(GTest CONFIG REQUIRED)

add_executable(asocktest asocktest.cpp)
target_link_libraries(asocktest PRIVATE GTest::gtest GTest::gtest_main asock)

add_executable(buffertest buffer_test.cpp )
target_include_directories(buffertest PRIVATE
    ${CMAKE_SOURCE_DIR}/include/asock/internal
)
target_link_libraries(buffertest PRIVATE GTest::gtest GTest::gtest_main )

add_executable(filetest file_test.cpp)
target_link_libraries(filetest PRIVATE GTest::gtest GTest::gtest_main asock)

add_executable(regressiontest regression_test.cpp macro_test.cpp)
target_link_libraries(regressiontest PRIVATE GTest::gtest GTest::gtest_main asock)

add_executable(websockettest websocket_test.cpp)
target_link_libraries(websockettest PRIVATE GTest::gtest GTest::gtest_main asock)

add_executable(websocketclienttest websocket_client_test.cpp)
target_link_libraries(websocketclienttest PRIVATE GTest::gtest GTest::gtest_main asock)

add_executable(addresstest address_test.cpp)
target_link_libraries(addresstest PRIVATE GTest::gtest GTest::gtest_main asock)

add_executable(socketoptiontest socket_option_test.cpp)
target_link_libraries(socketoptiontest PRIVATE GTest::gtest GTest::gtest_main asock)

add_executable(reconnecttest reconnect_test.cpp)
target_link_libraries(reconnecttest PRIVATE GTest::gtest GTest::gtest_main asock)

add_executable(errortest error_test.cpp)
target_link_libraries(errortest PRIVATE GTest::gtest GTest::gtest_main asock)

if(TARGET asock::tls)
  add_executable(tlstest tls_test.cpp)
  target_link_libraries(tlstest PRIVATE GTest::gtest GTest::gtest_main asock::tls)
endif()
