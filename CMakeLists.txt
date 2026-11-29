cmake_minimum_required(VERSION 3.16)
project(TcpClientWorkspace LANGUAGES C CXX)

if(NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/bin")
endif()

enable_testing()

add_subdirectory(code)
add_subdirectory(test)
