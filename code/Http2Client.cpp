/**
 * @file Http2Client.cpp
 * @brief Implementation of the queue-free Ultra-Low-Latency Http2Client class.
 */

#include "Http2Client.hpp"

#include <cstdio>
#include <new>
#include <utility>

namespace http2::client {

namespace {

/// Marks the engine as busy while nghttp2 may invoke callbacks; the caller holds m_engineMutex.
class EngineCallScope final {
public:
    explicit EngineCallScope(int& depth) noexcept : m_depth(depth) {
        ++m_depth;
    }
    ~EngineCallScope() noexcept {
        --m_depth;
    }
    EngineCallScope(const EngineCallScope&) = delete;
    EngineCallScope& operator=(const EngineCallScope&) = delete;

private:
    int& m_depth;
};

} // namespace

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
    if (!m_config.isValid() || insideEngineCallback()) {
        return false;
    }

    (void)close();

    if (!m_streamManager.init()) {
        return false;
    }

    if (!m_engine.init(&m_streamManager)) {
        return false;
    }

    bool ok = false;
    {
        // Held until the preface is sent, so the RX thread cannot process the server's first
        // frames before m_transport is set.
        const std::lock_guard<std::recursive_mutex> lock(m_engineMutex);
        m_sessionAlive.store(true, std::memory_order_release);

        // Construct TcpClient after session & stream state are ready.
        m_transport.reset(new (std::nothrow) TcpClient(
            m_config.tcpConfig, &Http2Client::onTcpDataReceived, this));

        // Immediately transmit the HTTP/2 Client Connection Preface + initial SETTINGS frame.
        ok = m_transport && m_transport->isConnected() && flushOutbound();
    }

    if (!ok) {
        (void)close(); // Outside the lock: close() joins the RX thread, which may be waiting for it.
        return false;
    }
    return true;
}

std::int32_t Http2Client::sendRequest(const Http2Request& request,
                                      ResponseCallback callback,
                                      void* userContext) noexcept {
    if (request.method.empty() || request.path.empty()) [[unlikely]] {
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

    // Submit, register and flush under one lock: the RX thread cannot send or answer this stream
    // before its callback is registered.
    const std::lock_guard<std::recursive_mutex> lock(m_engineMutex);
    if (!isConnected()) [[unlikely]] {
        return -1;
    }

    // Fail before nghttp2 queues the request: once submitted it is sent even if no slot is free
    // to receive its response, and the app would retry a request the server already processed.
    if (m_streamManager.activeStreamCount() >= StreamManager::kMaxSlots) [[unlikely]] {
        return -1;
    }

    const std::int32_t streamId = m_engine.submitRequest(
        combinedHeaders, totalHeaders, request.body, request.bodySize);

    if (streamId <= 0) [[unlikely]] {
        return -1;
    }

    if (!m_streamManager.registerStream(streamId, callback, userContext)) [[unlikely]] {
        return -1; // Unreachable: a free slot was checked above and the lock is still held.
    }

    if (m_engineDepth > 0) {
        // Called from a ResponseCallback while nghttp2 is mid-call: the outer handleRxData() or
        // flushOutbound() sends these frames when nghttp2 returns.
        return streamId;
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

    if (insideEngineCallback()) {
        // Called from a ResponseCallback: the engine and transport are still on this thread's stack.
        // Only stop the session here; the owner's next close() or the destructor frees them.
        return false;
    }

    bool transportClosed = true;
    if (m_transport) {
        // Join the RX thread without holding the lock: it may be waiting for it in handleRxData().
        transportClosed = m_transport->close();

        // Wait for a sendRequest() still running on another thread before freeing its state.
        const std::lock_guard<std::recursive_mutex> lock(m_engineMutex);
        m_transport.reset();
        m_engine.reset();
        m_streamManager.clear();
    }

    return transportClosed;
}

bool Http2Client::insideEngineCallback() const noexcept {
    const std::lock_guard<std::recursive_mutex> lock(m_engineMutex);
    return m_engineDepth > 0;
}

bool Http2Client::flushOutbound() noexcept {
    // Caller holds m_engineMutex.
    if (!m_transport) [[unlikely]] {
        return false;
    }

    // nghttp2 may close streams (and run ResponseCallbacks) while producing output.
    const EngineCallScope scope(m_engineDepth);

    const std::byte* outBuffer = nullptr;
    while (const std::size_t outBytes = m_engine.popOutboundData(outBuffer)) {
        if (!m_transport->send(outBuffer, outBytes)) [[unlikely]] {
            return false;
        }
    }
    return true;
}

void Http2Client::handleRxData(const std::byte* data, std::size_t size) noexcept {
    if (!data || size == 0) [[unlikely]] {
        return;
    }

    const std::lock_guard<std::recursive_mutex> lock(m_engineMutex);
    if (!m_sessionAlive.load(std::memory_order_acquire)) [[unlikely]] {
        return;
    }

    bool fed = false;
    {
        const EngineCallScope scope(m_engineDepth); // ResponseCallbacks run inside feedData().
        fed = m_engine.feedData(data, size);
    }

    if (!fed || !flushOutbound()) [[unlikely]] {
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

} // namespace http2::client
