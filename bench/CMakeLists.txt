cmake_minimum_required(VERSION 3.14)

project(asockbench)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# A benchmark without optimization is meaningless.
get_property(is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT is_multi_config AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)
find_path(ASIO_INCLUDE_DIR asio.hpp)
if(NOT ASIO_INCLUDE_DIR)
  message(FATAL_ERROR "Asio not found. vcpkg: 'vcpkg install asio', Ubuntu: 'apt install libasio-dev', "
                      "macOS: 'brew install asio', or set -DASIO_INCLUDE_DIR=<folder of asio.hpp>")
endif()

function(add_bench name)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} PRIVATE Threads::Threads)
  if(WIN32)
    target_compile_definitions(${name} PRIVATE _WIN32_WINNT=0x0A00 _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(${name} PRIVATE ws2_32 mswsock)
    if(MSVC)
      target_compile_options(${name} PRIVATE /W4 /wd4819)
    endif()
  else()
    target_compile_options(${name} PRIVATE -Wall -Wextra)
  endif()
endfunction()

add_bench(echo_asock)
target_link_libraries(echo_asock PRIVATE asock)

add_bench(echo_asio)
add_bench(loadgen)
foreach(name echo_asio loadgen)
  target_include_directories(${name} SYSTEM PRIVATE ${ASIO_INCLUDE_DIR})
  target_compile_definitions(${name} PRIVATE ASIO_STANDALONE)
endforeach()
