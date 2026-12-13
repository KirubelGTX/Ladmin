# CMakeLists.txt
# Standalone build for netcon daemon (PC + Android).
# Globs *.cc in this folder so files added/removed during dev are auto-picked.

cmake_minimum_required(VERSION 3.16)
project(netcon CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

file(GLOB NETCON_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.cc")

add_executable(netcon ${NETCON_SOURCES})

if(ANDROID)
    target_link_options(netcon PRIVATE -static-libstdc++)
endif()

set_target_properties(netcon PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)