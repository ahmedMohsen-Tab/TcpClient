#ifndef HTTP2_CLIENT_HPP_
#define HTTP2_CLIENT_HPP_

#include "Http2ClientConfig.hpp"
#include "Http2Request.hpp"
#include "Http2Response.hpp"
#include "StreamManager.hpp"
#include "nghttp2/nghttp2Engine.hpp"
#include "tcpConnection/tcpClient.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

/**
 * @file Http2Client.hpp
 * @brief Ultra-Low-Latency (ULL) HTTP/2 cleartext (h2c) client built on NgHttp2Engine and TcpClient.
 */

/**
 * @class Http2Client
 * @brief High-performance single-owner HTTP/2 client orchestrating framing, stream routing, and TCP I/O.
 *
 * @par Threading & Lock-Free Architecture:
 * - **Owner Thread:** Executes @ref connect, @ref sendRequest, @ref poll, and @ref close. Both
 *   @c NgHttp2Engine and @c TcpClient::send() run exclusively on this single owner thread with
 *   zero mutexes or lock contention.
 * - **Dedicated RX Thread (inside @c TcpClient):** Pushes raw socket bytes into a pre-faulted,
 *   cache-line-aligned (`alignas(64)`) lock-free Single-Producer / Single-Consumer (SPSC) ring buffer.
 * - **Zero-Copy Span Drain:** @ref poll drains contiguous byte spans directly from the SPSC ring
 *   into @c NgHttp2Engine::feedData(), dispatches decoded responses via @c StreamManager, and
 *   automatically flushes any outbound HTTP/2 control frames (@c SETTINGS/@c PING ACKs, @c WINDOW_UPDATE).
 */
class Http2Client final {
public:
    /**
     * @brief Callback type invoked on the owner thread (inside @ref poll) when a response completes.
     */
    using ResponseCallback = StreamManager::ResponseCallback;

    /**
     * @brief Constructs an unconnected Http2Client with the given configuration.
     * @param[in] config Endpoint, ULL socket tuning, and HTTP/2 client configuration.
     */
    explicit Http2Client(Http2ClientConfig config) noexcept;

    /**
     * @brief Destructor. Cleanly stops the transport thread and releases protocol/ring resources.
     */
    ~Http2Client() noexcept;

    Http2Client(const Http2Client&) = delete;
    Http2Client& operator=(const Http2Client&) = delete;
    Http2Client(Http2Client&&) = delete;
    Http2Client& operator=(Http2Client&&) = delete;

    /**
     * @brief Pre-warms HTTP/2 engine & RX ring memory, opens the TCP connection, and transmits
     *        the HTTP/2 client connection preface + initial @c SETTINGS frame.
     *
     * @return @c true if connected and HTTP/2 preface was sent; @c false on failure.
     */
    [[nodiscard]] bool connect() noexcept;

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
                                           void* userContext = nullptr) noexcept;

    /**
     * @brief Drains inbound bytes from the lock-free RX ring into @c NgHttp2Engine, dispatches
     *        completed responses, and flushes any pending outbound HTTP/2 control frames.
     *
     * @return @c true if the HTTP/2 session and TCP connection remain healthy; @c false on error/disconnect.
     */
    bool poll() noexcept;

    /**
     * @brief Queries whether the underlying TCP transport and HTTP/2 session are active.
     */
    [[nodiscard]] bool isConnected() const noexcept;

    /**
     * @brief Returns the number of currently in-flight HTTP/2 request streams.
     */
    [[nodiscard]] std::size_t activeStreams() const noexcept {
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
    bool close() noexcept;

private:
    [[nodiscard]] bool initRxRing(std::size_t capacityBytes) noexcept;
    void destroyRxRing() noexcept;
    [[nodiscard]] bool flushOutbound() noexcept;
    void pushRxBytes(const std::byte* data, std::size_t size) noexcept;

    static void onTcpDataReceived(void* userContext,
                                  const std::byte* data,
                                  std::size_t size) noexcept;

private:
    Http2ClientConfig m_config {};
    std::string m_resolvedAuthority {};

    StreamManager m_streamManager {};
    NgHttp2Engine m_engine {};

    // Pre-faulted lock-free SPSC RX ring buffer (power-of-two size).
    std::byte* m_rxRing {nullptr};
    std::size_t m_rxRingMask {0};

    alignas(64) std::atomic<std::size_t> m_rxWritePos {0}; ///< Written exclusively by TCP RX thread.
    alignas(64) std::atomic<std::size_t> m_rxReadPos {0};  ///< Written exclusively by owner thread.
    alignas(64) std::atomic<bool> m_closing {false};       ///< Signals RX backpressure spin to abort.

    std::unique_ptr<TcpClient> m_transport {};             ///< Created last in connect(), closed first.
};

#endif // HTTP2_CLIENT_HPP_
