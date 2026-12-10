#ifndef HTTP2_CLIENT_I_HTTP2_CLIENT_HPP_
#define HTTP2_CLIENT_I_HTTP2_CLIENT_HPP_

#include "Http2Request.hpp"
#include "Http2Response.hpp"

#include <cstddef>
#include <cstdint>

namespace http2::client {

/**
 * @file IHttp2Client.hpp
 * @brief Abstract C++ interface for an HTTP/2 client isolating upper layers (e.g. 5G SBI) from transport details.
 */

/**
 * @class IHttp2Client
 * @brief Pure virtual HTTP/2 client contract decoupling callers from @c NgHttp2Engine and @c TcpClient.
 */
class IHttp2Client {
public:
    /**
     * @brief Direct C-style callback invoked when an HTTP/2 response stream completes.
     *
     * @param[in] userContext Caller-provided opaque pointer registered with the request.
     * @param[in] response    Decoded HTTP/2 response (valid for the duration of the callback).
     */
    using ResponseCallback = void (*)(void* userContext, const Http2Response& response) noexcept;

    virtual ~IHttp2Client() = default;

    /**
     * @brief Establishes the underlying connection and sends the HTTP/2 client connection preface.
     * @return @c true if connected and initialized; @c false on failure.
     */
    [[nodiscard]] virtual bool connect() noexcept = 0;

    /**
     * @brief Submits an HTTP/2 request for transmission on a new stream.
     *
     * @param[in] request     HTTP/2 request pseudo-headers, custom headers, and optional payload.
     * @param[in] callback    Completion callback invoked when the response finishes arriving.
     * @param[in] userContext Optional opaque pointer forwarded to @p callback.
     * @return Newly assigned positive odd HTTP/2 stream ID on success, or @c -1 on failure.
     */
    [[nodiscard]] virtual std::int32_t sendRequest(const Http2Request& request,
                                                   ResponseCallback callback,
                                                   void* userContext = nullptr) noexcept = 0;

    /**
     * @brief Queries whether the HTTP/2 connection and session are currently active.
     * @return @c true if connected; @c false otherwise.
     */
    [[nodiscard]] virtual bool isConnected() const noexcept = 0;

    /**
     * @brief Returns the number of currently open in-flight HTTP/2 streams.
     */
    [[nodiscard]] virtual std::size_t activeStreams() const noexcept = 0;

    /**
     * @brief Cleanly closes the connection and resets session state.
     * @return @c true if closed cleanly; @c false otherwise.
     */
    virtual bool close() noexcept = 0;
};

} // namespace http2::client

#endif // HTTP2_CLIENT_I_HTTP2_CLIENT_HPP_
