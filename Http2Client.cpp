/**
 * @file Http2Client.cpp
 * @brief Implementation of the Ultra-Low-Latency Http2Client class.
 */

#include "Http2Client.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define HTTP2_CPU_PAUSE() _mm_pause()
#elif defined(__aarch64__)
#define HTTP2_CPU_PAUSE() asm volatile("yield" ::: "memory")
#else
#define HTTP2_CPU_PAUSE() ((void)0)
#endif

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
    destroyRxRing();
}

bool Http2Client::connect() noexcept {
    if (!m_config.isValid()) {
        return false;
    }

    (void)close();

    if (!initRxRing(m_config.rxRingBufferBytes)) {
        return false;
    }

    if (!m_streamManager.init()) {
        destroyRxRing();
        return false;
    }

    if (!m_engine.init(&m_streamManager)) {
        destroyRxRing();
        return false;
    }

    m_closing.store(false, std::memory_order_release);

    // Construct TcpClient last so RX thread only starts after ring/engine/stream state is ready.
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

    // Uninitialized stack array; only [0 .. totalHeaders - 1] are written.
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
        return -1;
    }

    return streamId;
}

bool Http2Client::poll() noexcept {
    if (!m_transport) [[unlikely]] {
        return false;
    }

    // Drain all available contiguous spans from the lock-free SPSC RX ring buffer.
    const std::size_t writePos = m_rxWritePos.load(std::memory_order_acquire);
    std::size_t readPos = m_rxReadPos.load(std::memory_order_relaxed);
    const std::size_t capacity = m_rxRingMask + 1U;

    while (readPos < writePos) {
        const std::size_t available = writePos - readPos;
        const std::size_t offset = readPos & m_rxRingMask;
        const std::size_t contiguous = std::min(available, capacity - offset);

        if (!m_engine.feedData(m_rxRing + offset, contiguous)) [[unlikely]] {
            (void)close();
            return false;
        }

        readPos += contiguous;
        m_rxReadPos.store(readPos, std::memory_order_release);
    }

    // Flush any control frames queued by nghttp2 during feedData (SETTINGS ACK, PING ACK, WINDOW_UPDATE).
    if (!flushOutbound()) [[unlikely]] {
        return false;
    }

    return m_transport->isConnected() && m_engine.isAlive();
}

bool Http2Client::isConnected() const noexcept {
    return m_transport && m_transport->isConnected() && m_engine.isAlive();
}

bool Http2Client::close() noexcept {
    m_closing.store(true, std::memory_order_release);

    bool transportClosed = true;
    if (m_transport) {
        transportClosed = m_transport->close();
        m_transport.reset();
    }

    m_engine.reset();
    m_streamManager.clear();
    m_rxWritePos.store(0, std::memory_order_relaxed);
    m_rxReadPos.store(0, std::memory_order_relaxed);

    return transportClosed;
}

bool Http2Client::initRxRing(std::size_t capacityBytes) noexcept {
    if (m_rxRing && (m_rxRingMask + 1U) == capacityBytes) {
        m_rxWritePos.store(0, std::memory_order_relaxed);
        m_rxReadPos.store(0, std::memory_order_relaxed);
        return true;
    }

    destroyRxRing();

    void* raw = nullptr;
    if (::posix_memalign(&raw, 64, capacityBytes) != 0 || !raw) {
        return false;
    }

    m_rxRing = static_cast<std::byte*>(raw);
    m_rxRingMask = capacityBytes - 1U;

    // Pre-fault all ring buffer pages on the cold startup path.
    std::memset(m_rxRing, 0, capacityBytes);

    m_rxWritePos.store(0, std::memory_order_relaxed);
    m_rxReadPos.store(0, std::memory_order_relaxed);
    return true;
}

void Http2Client::destroyRxRing() noexcept {
    std::free(m_rxRing);
    m_rxRing = nullptr;
    m_rxRingMask = 0;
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

void Http2Client::pushRxBytes(const std::byte* data, std::size_t size) noexcept {
    if (!data || size == 0 || !m_rxRing) [[unlikely]] {
        return;
    }

    const std::size_t capacity = m_rxRingMask + 1U;
    std::size_t writePos = m_rxWritePos.load(std::memory_order_relaxed);
    std::size_t remaining = size;
    const std::byte* src = data;

    while (remaining > 0) {
        const std::size_t readPos = m_rxReadPos.load(std::memory_order_acquire);
        const std::size_t used = writePos - readPos;
        if (used >= capacity) [[unlikely]] {
            if (m_closing.load(std::memory_order_relaxed)) {
                return;
            }
            HTTP2_CPU_PAUSE();
            continue;
        }

        const std::size_t freeSpace = capacity - used;
        const std::size_t toWrite = std::min(remaining, freeSpace);
        const std::size_t offset = writePos & m_rxRingMask;
        const std::size_t firstChunk = std::min(toWrite, capacity - offset);

        std::memcpy(m_rxRing + offset, src, firstChunk);
        if (toWrite > firstChunk) {
            std::memcpy(m_rxRing, src + firstChunk, toWrite - firstChunk);
        }

        writePos += toWrite;
        m_rxWritePos.store(writePos, std::memory_order_release);

        src += toWrite;
        remaining -= toWrite;
    }
}

void Http2Client::onTcpDataReceived(void* userContext,
                                    const std::byte* data,
                                    std::size_t size) noexcept {
    static_cast<Http2Client*>(userContext)->pushRxBytes(data, size);
}
