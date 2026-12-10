#ifndef HTTP2_CLIENT_NGHTTP2_ENGINE_HPP_
#define HTTP2_CLIENT_NGHTTP2_ENGINE_HPP_

#include "IHttp2Engine.hpp"

#include <cstddef>
#include <cstdint>

/**
 * @file nghttp2Engine.hpp
 * @brief Concrete HTTP/2 client protocol engine backed by the nghttp2 C library.
 */

/// Forward declaration of the opaque nghttp2 C session handle to avoid leaking C headers.
struct nghttp2_session;

namespace http2::client {

/**
 * @class NgHttp2Engine
 * @brief RAII C++ adapter encapsulating @c nghttp2_session behind @ref IHttp2Engine.
 *
 * @par Responsibilities:
 * - Manages the lifecycle of an underlying @c nghttp2_session client instance.
 * - Serializes outbound HTTP/2 requests and control frames via @c nghttp2_session_mem_send2.
 * - Decodes inbound byte streams via @c nghttp2_session_mem_recv2 and forwards decoded
 *   headers, data chunks, and stream closure notifications to @ref IHttp2EngineListener.
 * - Hides all @c nghttp2 C types, macros, and static C callback functions inside the @c .cpp file.
 *
 * @warning Not thread-safe. Like @c TcpClient's TX path, all calls on a single @c NgHttp2Engine
 *          instance must be invoked from a single owner thread (or be externally synchronized).
 */
class NgHttp2Engine final : public IHttp2Engine {
public:
    /**
     * @brief Internal per-stream request payload buffer node (defined in @c nghttp2Engine.cpp).
     */
    struct StreamBodyBuffer;

    /**
     * @brief Constructs an uninitialized NgHttp2Engine instance.
     * @note Call @ref init before submitting requests or processing network bytes.
     */
    NgHttp2Engine() noexcept = default;

    /**
     * @brief Destructor. Releases the underlying @c nghttp2_session resource if initialized.
     */
    ~NgHttp2Engine() noexcept override;

    NgHttp2Engine(const NgHttp2Engine&) = delete;
    NgHttp2Engine& operator=(const NgHttp2Engine&) = delete;
    NgHttp2Engine(NgHttp2Engine&&) = delete;
    NgHttp2Engine& operator=(NgHttp2Engine&&) = delete;

    /**
     * @brief Initializes the @c nghttp2 client session, binds callbacks, and queues @c SETTINGS.
     *
     * If a previous session was active, it is cleanly destroyed before re-initializing.
     *
     * @param[in] listener Pointer to the observer receiving decoded HTTP/2 stream events.
     *                     Must not be @c nullptr and must outlive this engine's active session.
     * @return @c true if the @c nghttp2 session and initial @c SETTINGS frame were queued;
     *         @c false on allocation failure or invalid @p listener.
     */
    [[nodiscard]] bool init(IHttp2EngineListener* listener) noexcept override;

    /**
     * @brief Submits an HTTP/2 request to @c nghttp2.
     *
     * Converts @p headers into @c nghttp2_nv entries, attaches @p body (if non-empty),
     * and queues @c HEADERS (and @c DATA) frames for outbound serialization.
     *
     * @param[in] headers     Array of pseudo-headers (@c :method, @c :path, @c :scheme, @c :authority)
     *                        followed by regular headers.
     * @param[in] headerCount Number of header fields in @p headers.
     * @param[in] body        Optional pointer to contiguous request body bytes.
     * @param[in] bodySize    Size of @p body in bytes.
     * @return Positive HTTP/2 stream ID assigned by @c nghttp2, or @c -1 on error.
     */
    [[nodiscard]] std::int32_t submitRequest(const Http2HeaderField* headers,
                                             std::size_t headerCount,
                                             const std::byte* body = nullptr,
                                             std::size_t bodySize = 0) noexcept override;

    /**
     * @brief Feeds raw received TCP bytes into @c nghttp2_session_mem_recv.
     *
     * @param[in] data Pointer to the contiguous buffer of received network bytes.
     * @param[in] size Number of bytes in @p data.
     * @return @c true if @c nghttp2 consumed the buffer without fatal error; @c false otherwise.
     */
    [[nodiscard]] bool feedData(const std::byte* data,
                                std::size_t size) noexcept override;

    /**
     * @brief Pulls the next contiguous block of serialized HTTP/2 bytes via @c nghttp2_session_mem_send.
     *
     * @param[out] outData Receives a pointer to @c nghttp2's internal outbound frame buffer,
     *                     or @c nullptr if no bytes are pending or an error occurred.
     * @return Number of bytes ready to transmit (> 0), or @c 0 when outbound queue is empty.
     */
    [[nodiscard]] std::size_t popOutboundData(const std::byte*& outData) noexcept override;

    /**
     * @brief Checks whether @c nghttp2 still wants to read or write on the session.
     * @return @c true if the session is initialized and active; @c false otherwise.
     */
    [[nodiscard]] bool isAlive() const noexcept override;

    /**
     * @brief Explicitly destroys the active @c nghttp2_session and resets internal state.
     */
    void reset() noexcept;

    /**
     * @brief Accesses the bound stream event listener (used internally by @c .cpp C callbacks).
     * @return Pointer to the active @ref IHttp2EngineListener, or @c nullptr if uninitialized.
     */
    [[nodiscard]] IHttp2EngineListener* listener() const noexcept {
        return m_listener;
    }

    /**
     * @brief Releases any buffered outbound request body associated with a closed stream.
     * @param[in] streamId Identifier of the closed HTTP/2 stream.
     */
    void releaseStreamBody(std::int32_t streamId) noexcept;

private:
    nghttp2_session* m_session {nullptr};       ///< Opaque nghttp2 client session handle.
    IHttp2EngineListener* m_listener {nullptr}; ///< Observer notified on decoded stream events.
    StreamBodyBuffer* m_activeBodies {nullptr}; ///< Singly-linked list of in-flight request bodies.
    std::uint32_t m_maxConcurrentStreams {100}; ///< Local max concurrent streams advertised in SETTINGS.
    std::uint32_t m_initialWindowSize {65535};  ///< Local stream flow-control window size in bytes.
};

} // namespace http2::client

#endif // HTTP2_CLIENT_NGHTTP2_ENGINE_HPP_
