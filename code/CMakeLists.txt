cmake_minimum_required(VERSION 3.16)
project(Http2Client LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../bin")
endif()

find_package(Threads REQUIRED)

# Build bundled libnghttp2 as a static library only (no extra tools/docs/tests).
if(NOT TARGET nghttp2_static)
    set(ENABLE_LIB_ONLY ON CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(ENABLE_DOC OFF CACHE BOOL "" FORCE)
    set(ENABLE_FAILMALLOC OFF CACHE BOOL "" FORCE)
    add_subdirectory(nghttp2/nghttp2 EXCLUDE_FROM_ALL)
endif()

add_executable(http2_client
    main.cpp
    Http2Client.cpp
    StreamManager.cpp
    tcpConnection/tcpClient.cpp
    nghttp2/nghttp2Engine.cpp
)

target_include_directories(http2_client PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/nghttp2
    ${CMAKE_CURRENT_SOURCE_DIR}/tcpConnection
)

target_compile_options(http2_client PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

target_link_libraries(http2_client PRIVATE
    nghttp2_static
    Threads::Threads
)
