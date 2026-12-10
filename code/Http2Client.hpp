#ifndef HTTP2_CLIENT_HPP_
#define HTTP2_CLIENT_HPP_

#include "Http2ClientConfig.hpp"
#include "Http2Request.hpp"
#include "Http2Response.hpp"
#include "IHttp2Client.hpp"
#include "StreamManager.hpp"
#include "nghttp2/nghttp2Engine.hpp"
#include "tcpConnection/tcpClient.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace http2::client {

/**
 * @file Http2Client.hpp
 * @brief Queue-free Ultra-Low-Latency (ULL) HTTP/2 cleartext (h2c) client.
 */

/**
 * @class Http2Client
 * @brief Direct HTTP/2 client orchestrating framing, stream routing, and TCP I/O without queues.
 * @details One mutex serializes the nghttp2 engine and the socket between the caller's threads and
 *          the RX thread. ResponseCallbacks run with that mutex held: they may call sendRequest(),
 *          and close() from a callback only stops the session (the owner's next close() frees it).
 */
class Http2Client final : public IHttp2Client {
public:
    /**
     * @brief Callback type invoked when an HTTP/2 response stream completes.
     */
    using ResponseCallback = IHttp2Client::ResponseCallback;

    /**
     * @brief Constructs an unconnected Http2Client with the given configuration.
     * @param[in] config Endpoint, ULL socket tuning, and HTTP/2 client configuration.
     */
    explicit Http2Client(Http2ClientConfig config) noexcept;

    /**
     * @brief Destructor. Cleanly stops the transport and releases protocol resources.
     */
    ~Http2Client() noexcept override;

    Http2Client(const Http2Client&) = delete;
    Http2Client& operator=(const Http2Client&) = delete;
    Http2Client(Http2Client&&) = delete;
    Http2Client& operator=(Http2Client&&) = delete;

    /**
     * @brief Initializes HTTP/2 state, opens the TCP connection, and transmits the
     *        HTTP/2 client connection preface + initial @c SETTINGS frame.
     *
     * @return @c true if connected and HTTP/2 preface was sent; @c false on failure.
     */
    [[nodiscard]] bool connect() noexcept override;

    /**
     * @brief Submits an HTTP/2 request and immediately transmits the serialized frames over TCP.
     *
     * @param[in] request     Request pseudo-headers, custom headers, and optional payload.
     * @param[in] callback    Completion handler invoked when the response stream closes.
     * @param[in] userContext Optional caller context forwarded to @p callback.
     * @return Positive odd HTTP/2 stream ID on success, or @c -1 on failure.
     */
    [[nodiscard]] std::int32_t sendRequest(const Http2Request& request,
                                           ResponseCallback callback,
                                           void* userContext = nullptr) noexcept override;

    /**
     * @brief Queries whether the underlying TCP transport and HTTP/2 session are active.
     */
    [[nodiscard]] bool isConnected() const noexcept override;

    /**
     * @brief Returns the number of currently in-flight HTTP/2 request streams.
     */
    [[nodiscard]] std::size_t activeStreams() const noexcept override {
        const std::lock_guard<std::recursive_mutex> lock(m_engineMutex);
        return m_streamManager.activeStreamCount();
    }

    /**
     * @brief Accesses the HTTP/2 engine through its abstract interface.
     */
    [[nodiscard]] IHttp2Engine& engine() noexcept {
        return m_engine;
    }

    /**
     * @brief Cleanly shuts down the TCP connection, joins the RX thread, and resets HTTP/2 state.
     * @return @c true if closed cleanly; @c false otherwise.
     */
    bool close() noexcept override;

private:
    [[nodiscard]] bool flushOutbound() noexcept;
    [[nodiscard]] bool insideEngineCallback() const noexcept;
    void handleRxData(const std::byte* data, std::size_t size) noexcept;

    static void onTcpDataReceived(void* userContext,
                                  const std::byte* data,
                                  std::size_t size) noexcept;

private:
    Http2ClientConfig m_config {};
    std::string m_resolvedAuthority {};

    StreamManager m_streamManager {};
    NgHttp2Engine m_engine {};

    std::atomic<bool> m_sessionAlive {false};

    /// Serializes m_engine, m_streamManager and m_transport->send() between the caller's threads and
    /// the RX thread. Recursive because a ResponseCallback (run with the lock held) may call sendRequest().
    mutable std::recursive_mutex m_engineMutex {};
    /// > 0 while nghttp2 is running inside feedData() or popOutboundData() and may invoke callbacks.
    /// Guarded by m_engineMutex.
    int m_engineDepth {0};
    std::unique_ptr<TcpClient> m_transport {}; ///< Created last in connect(), closed first.
};

} // namespace http2::client

#endif // HTTP2_CLIENT_HPP_
