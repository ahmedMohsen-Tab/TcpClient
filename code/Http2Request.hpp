#ifndef HTTP2_CLIENT_HTTP2_REQUEST_HPP_
#define HTTP2_CLIENT_HTTP2_REQUEST_HPP_

#include "nghttp2/IHttp2Engine.hpp"

#include <array>
#include <cstddef>
#include <string_view>

namespace http2::client {

/**
 * @file Http2Request.hpp
 * @brief Zero-allocation HTTP/2 request descriptor for Ultra-Low-Latency submission.
 */

/**
 * @struct Http2Request
 * @brief Lightweight, stack-friendly HTTP/2 outbound request descriptor.
 *
 * Uses non-owning @c std::string_view fields and a fixed inline header array so
 * constructing and submitting requests incurs zero dynamic memory allocations.
 */
struct Http2Request {
    /**
     * @brief Maximum number of custom (non-pseudo) headers stored inline per request.
     */
    static constexpr std::size_t kMaxCustomHeaders = 28;

    std::string_view method {"GET"};    ///< HTTP method pseudo-header (@c :method).
    std::string_view path {"/"};        ///< Request path pseudo-header (@c :path).
    std::string_view scheme {};         ///< Optional @c :scheme override (defaults to client config).
    std::string_view authority {};      ///< Optional @c :authority override (defaults to client config).

    /**
     * @brief Fixed inline storage for additional HTTP headers (e.g. "content-type", "accept").
     */
    std::array<Http2HeaderField, kMaxCustomHeaders> headers {};
    std::size_t headerCount {0};        ///< Number of populated entries in @ref headers.

    const std::byte* body {nullptr};    ///< Pointer to optional request body payload.
    std::size_t bodySize {0};           ///< Length of @ref body in bytes.

    /**
     * @brief Appends a custom lowercase HTTP header field to the inline array.
     *
     * @param[in] name  Lowercase header field name (e.g. "content-type").
     * @param[in] value Header field value (e.g. "application/json").
     * @return @c true if appended; @c false if @ref kMaxCustomHeaders capacity was reached.
     */
    [[nodiscard]] constexpr bool addHeader(std::string_view name,
                                           std::string_view value) noexcept {
        if (headerCount >= kMaxCustomHeaders) [[unlikely]] {
            return false;
        }
        headers[headerCount++] = Http2HeaderField {name, value};
        return true;
    }

    /**
     * @brief Attaches a string/JSON payload view as the request body.
     *
     * @param[in] payload Contiguous character view representing the body.
     */
    void setBody(std::string_view payload) noexcept {
        body = reinterpret_cast<const std::byte*>(payload.data());
        bodySize = payload.size();
    }
};

} // namespace http2::client

#endif // HTTP2_CLIENT_HTTP2_REQUEST_HPP_
