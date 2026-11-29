cmake_minimum_required(VERSION 3.16)
project(Http2ClientTests LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../bin")
endif()

find_package(Threads REQUIRED)
find_package(GTest QUIET)

if(TARGET GTest::gmock)
    set(GTEST_LIBS GTest::gtest GTest::gmock)
elseif(EXISTS "/usr/src/googletest/CMakeLists.txt")
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    set(BUILD_GMOCK ON CACHE BOOL "" FORCE)
    add_subdirectory("/usr/src/googletest" "${CMAKE_CURRENT_BINARY_DIR}/googletest" EXCLUDE_FROM_ALL)
    set(GTEST_LIBS gtest gmock)
else()
    message(FATAL_ERROR "GoogleTest/GoogleMock not found. Please install googletest / libgmock-dev.")
endif()

set(PROJECT_CODE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../code")

if(NOT TARGET nghttp2_static)
    set(ENABLE_LIB_ONLY ON CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(ENABLE_DOC OFF CACHE BOOL "" FORCE)
    set(ENABLE_FAILMALLOC OFF CACHE BOOL "" FORCE)
    add_subdirectory("${PROJECT_CODE_DIR}/nghttp2/nghttp2" "${CMAKE_CURRENT_BINARY_DIR}/nghttp2_lib" EXCLUDE_FROM_ALL)
endif()

enable_testing()

add_executable(http2_unit_tests
    main.cpp
    nghttp2/nghttp2EngineTest.cpp
    tcpConnection/UniqueFdTest.cpp
    tcpConnection/TcpClientTest.cpp
    http2/Http2ModelsTest.cpp
    http2/StreamManagerTest.cpp
    http2/Http2ClientTest.cpp
    "${PROJECT_CODE_DIR}/nghttp2/nghttp2Engine.cpp"
    "${PROJECT_CODE_DIR}/tcpConnection/tcpClient.cpp"
    "${PROJECT_CODE_DIR}/StreamManager.cpp"
    "${PROJECT_CODE_DIR}/Http2Client.cpp"
)

target_include_directories(http2_unit_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/mocks"
    "${PROJECT_CODE_DIR}"
    "${PROJECT_CODE_DIR}/nghttp2"
    "${PROJECT_CODE_DIR}/tcpConnection"
)

target_compile_options(http2_unit_tests PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)

target_link_libraries(http2_unit_tests PRIVATE
    nghttp2_static
    ${GTEST_LIBS}
    Threads::Threads
)

add_test(NAME http2_unit_tests COMMAND http2_unit_tests)
