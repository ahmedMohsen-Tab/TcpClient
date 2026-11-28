/**
 * @file main.cpp
 * @brief Example program sending an HTTP/2 (h2c) request through Http2Gateway to a local server.
 *
 * Usage:
 *   ./http2_client [host] [port] [path] [optional_post_body]
 *
 * Defaults:
 *   host = 127.0.0.1
 *   port = 8080
 *   path = /
 */

#include "Http2Gateway.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string_view>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define APP_CPU_PAUSE() _mm_pause()
#elif defined(__aarch64__)
#define APP_CPU_PAUSE() asm volatile("yield" ::: "memory")
#else
#define APP_CPU_PAUSE() ((void)0)
#endif

namespace {

struct RequestState {
    int statusCode {0};
    std::uint32_t errorCode {0};
    std::atomic<bool> completed {false};
};

/**
 * @brief Callback invoked on the gateway worker thread when the HTTP/2 response finishes arriving.
 */
void onResponseReceived(void* userContext, const Http2Response& response) noexcept {
    auto* state = static_cast<RequestState*>(userContext);
    state->statusCode = response.statusCode;
    state->errorCode = response.errorCode;

    std::cout << "\n=== HTTP/2 Response (Stream " << response.streamId << ") ===\n"
              << "Status Code : " << response.statusCode << "\n"
              << "Error Code  : " << response.errorCode << "\n"
              << "Headers (" << response.headerCount() << "):\n";

    for (std::size_t i = 0; i < response.headerCount(); ++i) {
        const Http2HeaderField hdr = response.headerAt(i);
        std::cout << "  " << hdr.name << ": " << hdr.value << "\n";
    }

    std::cout << "Body (" << response.bodySize() << " bytes):\n"
              << response.bodyAsStringView() << "\n";

    state->completed.store(true, std::memory_order_release);
}

} // namespace

int main(int argc, char* argv[]) {
    Http2GatewayConfig gatewayConfig {};
    gatewayConfig.clientConfig.tcpConfig.host = (argc > 1) ? argv[1] : "127.0.0.1";
    gatewayConfig.clientConfig.tcpConfig.port =
        (argc > 2) ? static_cast<std::uint16_t>(std::atoi(argv[2])) : 8080;
    gatewayConfig.clientConfig.tcpConfig.spinPollRx = false;
    gatewayConfig.clientConfig.tcpConfig.enableQuickAck = true;

    const std::string_view path = (argc > 3) ? argv[3] : "/";
    const std::string_view postBody = (argc > 4) ? argv[4] : "";

    Http2Gateway gateway(gatewayConfig);

    std::cout << "Starting Http2Gateway -> h2c://"
              << gatewayConfig.clientConfig.tcpConfig.host << ":"
              << gatewayConfig.clientConfig.tcpConfig.port << " ...\n";

    if (!gateway.start()) {
        std::cerr << "Failed to start Http2Gateway for "
                  << gatewayConfig.clientConfig.tcpConfig.host << ":"
                  << gatewayConfig.clientConfig.tcpConfig.port
                  << " (make sure your local HTTP/2 h2c server is listening).\n";
        return EXIT_FAILURE;
    }

    Http2Request request {};
    request.method = postBody.empty() ? "GET" : "POST";
    request.path = path;

    (void)request.addHeader("accept", "application/json, text/plain, */*");
    (void)request.addHeader("user-agent", "ull-http2-gateway/1.0");

    if (!postBody.empty()) {
        (void)request.addHeader("content-type", "application/json");
        request.setBody(postBody);
    }

    RequestState state {};
    if (!gateway.send(request, &onResponseReceived, &state)) {
        std::cerr << "Failed to enqueue HTTP/2 request into Http2Gateway.\n";
        (void)gateway.stop();
        return EXIT_FAILURE;
    }

    std::cout << "Enqueued " << request.method << " " << request.path
              << " via Http2Gateway::send(). Waiting for response...\n";

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!state.completed.load(std::memory_order_acquire)) {
        if (!gateway.isRunning() && !state.completed.load(std::memory_order_acquire)) {
            std::cerr << "Gateway stopped before response completed.\n";
            (void)gateway.stop();
            return EXIT_FAILURE;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            std::cerr << "Timed out waiting for HTTP/2 response.\n";
            (void)gateway.stop();
            return EXIT_FAILURE;
        }
        APP_CPU_PAUSE();
    }

    (void)gateway.stop();
    return (state.errorCode == 0 && state.statusCode > 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
