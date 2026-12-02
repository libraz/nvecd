cmake_minimum_required(VERSION 3.16)
project(nvecd_install_consumer LANGUAGES C CXX)

if(NOT NVECD_CONSUMER_VERSION)
  message(FATAL_ERROR "NVECD_CONSUMER_VERSION (major.minor) must be set")
endif()

find_package(nvecd ${NVECD_CONSUMER_VERSION} CONFIG REQUIRED)

add_executable(nvecd_cpp_consumer main.cpp)
target_link_libraries(nvecd_cpp_consumer PRIVATE nvecd::client)

add_executable(nvecd_c_consumer main.c)
target_link_libraries(nvecd_c_consumer PRIVATE nvecd::client)
