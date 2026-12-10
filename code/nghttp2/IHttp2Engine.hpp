#ifndef HTTP2_CLIENT_I_HTTP2_ENGINE_HPP_
#define HTTP2_CLIENT_I_HTTP2_ENGINE_HPP_

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace http2::client {

/**
 * @file IHttp2Engine.hpp
 * @brief Transport-agnostic C++ interface for an HTTP/2 framing and protocol engine.
 * 
 * Defines the five core actions any HTTP/2 engine must perform:
 *  - Initializing the session (init), 
 *  - Accepting new outgoing requests (submitRequest), 
 *  - Taking in raw incoming network bytes (feedData), 
 *  - Handing out packaged outgoing bytes (popOutboundData), 
 *  - Reporting if the connection is still open (isAlive).   
 */

/**
 * @struct Http2HeaderField
 * @brief Non-owning key-value view representing a single HTTP/2 header or pseudo-header.
 */
struct Http2HeaderField {
    std::string_view name {};  ///< Header field name (e.g. ":method", ":path", "content-type").
    std::string_view value {}; ///< Header field value (e.g. "GET", "/api/v1", "application/json").
};

/**
 * @class IHttp2EngineListener
 * @brief Observer interface notified by the HTTP/2 engine as incoming stream frames are decoded.
 *
 * Implemented by upper layers (such as @c StreamManager) to demultiplex and route
 * decoded headers, payload chunks, and stream completion events by @c streamId.
 * 
 * Because responses arrive asynchronously and mixed together over one wire, 
 * the engine uses this callback interface (onHeader, onDataChunk, onStreamClose) 
 * to notify the upper layer whenever a decoded piece of a specific streamId arrives.
 */
class IHttp2EngineListener {
public:
    virtual ~IHttp2EngineListener() = default;

    /**
     * @brief Invoked when a single decoded HTTP/2 header field is received for a stream.
     *
     * @param[in] streamId Identifier of the HTTP/2 stream the header belongs to.
     * @param[in] name     Decoded header name.
     * @param[in] value    Decoded header value.
     */
    virtual void onHeader(std::int32_t streamId,
                          std::string_view name,
                          std::string_view value) noexcept = 0;

    /**
     * @brief Invoked when a chunk of @c DATA frame payload arrives on a stream.
     *
     * @param[in] streamId Identifier of the HTTP/2 stream carrying the payload.
     * @param[in] data     Pointer to the decoded payload bytes.
     * @param[in] size     Number of bytes in @p data.
     */
    virtual void onDataChunk(std::int32_t streamId,
                             const std::byte* data,
                             std::size_t size) noexcept = 0;

    /**
     * @brief Invoked when an HTTP/2 stream is closed (response completed or reset).
     *
     * @param[in] streamId  Identifier of the closed HTTP/2 stream.
     * @param[in] errorCode HTTP/2 error code (@c 0 indicates normal @c NO_ERROR completion).
     */
    virtual void onStreamClose(std::int32_t streamId,
                               std::uint32_t errorCode) noexcept = 0;
};

/**
 * @class IHttp2Engine
 * @brief Abstract interface isolating HTTP/2 framing logic from raw C library calls.
 */
class IHttp2Engine {
public:
    virtual ~IHttp2Engine() = default;

    /**
     * @brief Initializes a new client-side HTTP/2 session and queues initial @c SETTINGS.
     *
     * @param[in] listener Observer receiving decoded stream events (must outlive the session).
     * @return @c true if initialization succeeded; @c false otherwise.
     */
    [[nodiscard]] virtual bool init(IHttp2EngineListener* listener) noexcept = 0;

    /**
     * @brief Queues a new HTTP/2 request for transmission.
     *
     * @param[in] headers     Pointer to an array of HTTP/2 pseudo-headers and standard headers.
     * @param[in] headerCount Number of elements in @p headers.
     * @param[in] body        Optional pointer to request payload bytes (may be @c nullptr if empty).
     * @param[in] bodySize    Number of payload bytes in @p body.
     * @return Newly assigned positive HTTP/2 stream ID on success, or @c -1 on failure.
     */
    [[nodiscard]] virtual std::int32_t submitRequest(const Http2HeaderField* headers,
                                                     std::size_t headerCount,
                                                     const std::byte* body = nullptr,
                                                     std::size_t bodySize = 0) noexcept = 0;

    /**
     * @brief Feeds raw inbound network bytes into the HTTP/2 decoder.
     *
     * Parses HTTP/2 frames and dispatches stream events synchronously to @ref IHttp2EngineListener.
     *
     * @param[in] data Pointer to raw bytes received from the transport layer.
     * @param[in] size Number of bytes in @p data.
     * @return @c true if all bytes were processed without fatal protocol errors; @c false otherwise.
     */
    [[nodiscard]] virtual bool feedData(const std::byte* data,
                                        std::size_t size) noexcept = 0;

    /**
     * @brief Obtains the next serialized outbound frame buffer ready for socket transmission.
     *
     * Call repeatedly until @c 0 is returned to drain all pending outbound HTTP/2 frames
     * (including requests, @c SETTINGS, @c PING ACKs, and @c WINDOW_UPDATE frames).
     *
     * @param[out] outData Set to point to the engine's internal contiguous outbound byte buffer.
     * @return Number of bytes available at @p outData, or @c 0 when no outbound data is pending.
     */
    [[nodiscard]] virtual std::size_t popOutboundData(const std::byte*& outData) noexcept = 0;

    /**
     * @brief Queries whether the HTTP/2 session remains active for reading or writing.
     * @return @c true if the session is active; @c false after @c GOAWAY / session termination.
     */
    [[nodiscard]] virtual bool isAlive() const noexcept = 0;
};

} // namespace http2::client

#endif // HTTP2_CLIENT_I_HTTP2_ENGINE_HPP_
