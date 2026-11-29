/**
 * @file Http2Client.cpp
 * @brief Implementation of the lock-free, queue-free Ultra-Low-Latency Http2Client class.
 */

#include "Http2Client.hpp"

#include <cstdio>
#include <new>
#include <utility>

Http2Client::Http2Client(Http2ClientConfig config) noexcept
    : m_config(std::move(config)) {
    if (!m_config.defaultAuthority.empty()) {
        m_resolvedAuthority = m_config.defaultAuthority;
    } else if (!m_config.tcpConfig.host.empty() && m_config.tcpConfig.port != 0) {
        char portBuf[8] {};
        std::snprintf(portBuf, sizeof(portBuf), ":%u", static_cast<unsigned>(m_config.tcpConfig.port));
        m_resolvedAuthority = m_config.tcpConfig.host + portBuf;
    }
}

Http2Client::~Http2Client() noexcept {
    (void)close();
}

bool Http2Client::connect() noexcept {
    if (!m_config.isValid()) {
        return false;
    }

    (void)close();

    if (!m_streamManager.init()) {
        return false;
    }

    if (!m_engine.init(&m_streamManager)) {
        return false;
    }

    m_sessionAlive.store(true, std::memory_order_release);

    // Construct TcpClient after session & stream state are ready.
    m_transport.reset(new (std::nothrow) TcpClient(
        m_config.tcpConfig, &Http2Client::onTcpDataReceived, this));

    if (!m_transport || !m_transport->isConnected()) {
        (void)close();
        return false;
    }

    // Immediately transmit the HTTP/2 Client Connection Preface + initial SETTINGS frame.
    if (!flushOutbound()) {
        (void)close();
        return false;
    }

    return true;
}

std::int32_t Http2Client::sendRequest(const Http2Request& request,
                                      ResponseCallback callback,
                                      void* userContext) noexcept {
    if (!isConnected() || request.method.empty() || request.path.empty()) [[unlikely]] {
        return -1;
    }

    const std::string_view scheme = request.scheme.empty()
                                        ? std::string_view(m_config.defaultScheme)
                                        : request.scheme;
    const std::string_view authority = request.authority.empty()
                                           ? std::string_view(m_resolvedAuthority)
                                           : request.authority;

    constexpr std::size_t kPseudoCount = 4U;
    constexpr std::size_t kMaxHeaders = kPseudoCount + Http2Request::kMaxCustomHeaders;
    const std::size_t totalHeaders = kPseudoCount + request.headerCount;
    if (totalHeaders > kMaxHeaders) [[unlikely]] {
        return -1;
    }

    Http2HeaderField combinedHeaders[kMaxHeaders];
    combinedHeaders[0] = Http2HeaderField {":method", request.method};
    combinedHeaders[1] = Http2HeaderField {":path", request.path};
    combinedHeaders[2] = Http2HeaderField {":scheme", scheme};
    combinedHeaders[3] = Http2HeaderField {":authority", authority};

    for (std::size_t i = 0; i < request.headerCount; ++i) {
        combinedHeaders[kPseudoCount + i] = request.headers[i];
    }

    const std::int32_t streamId = m_engine.submitRequest(
        combinedHeaders, totalHeaders, request.body, request.bodySize);

    if (streamId <= 0) [[unlikely]] {
        return -1;
    }

    if (!m_streamManager.registerStream(streamId, callback, userContext)) [[unlikely]] {
        return -1;
    }

    if (!flushOutbound()) [[unlikely]] {
        m_sessionAlive.store(false, std::memory_order_release);
        return -1;
    }

    return streamId;
}

bool Http2Client::isConnected() const noexcept {
    return m_transport && m_transport->isConnected() &&
           m_sessionAlive.load(std::memory_order_acquire);
}

bool Http2Client::close() noexcept {
    m_sessionAlive.store(false, std::memory_order_release);

    bool transportClosed = true;
    if (m_transport) {
        transportClosed = m_transport->close();
        m_transport.reset();
        m_engine.reset();
        m_streamManager.clear();
    }

    return transportClosed;
}

bool Http2Client::flushOutbound() noexcept {
    if (!m_transport) [[unlikely]] {
        return false;
    }

    const std::byte* outBuffer = nullptr;
    while (const std::size_t outBytes = m_engine.popOutboundData(outBuffer)) {
        if (!m_transport->send(outBuffer, outBytes)) [[unlikely]] {
            return false;
        }
    }
    return true;
}

void Http2Client::handleRxData(const std::byte* data, std::size_t size) noexcept {
    if (!data || size == 0 || !m_sessionAlive.load(std::memory_order_acquire)) [[unlikely]] {
        return;
    }

    if (!m_engine.feedData(data, size) || !flushOutbound()) [[unlikely]] {
        m_sessionAlive.store(false, std::memory_order_release);
        return;
    }

    if (!m_engine.isAlive()) {
        m_sessionAlive.store(false, std::memory_order_release);
    }
}

void Http2Client::onTcpDataReceived(void* userContext,
                                    const std::byte* data,
                                    std::size_t size) noexcept {
    static_cast<Http2Client*>(userContext)->handleRxData(data, size);
}
