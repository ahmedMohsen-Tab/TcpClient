#ifndef HTTP2_CLIENT_HTTP2_RESPONSE_HPP_
#define HTTP2_CLIENT_HTTP2_RESPONSE_HPP_

#include "nghttp2/IHttp2Engine.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace http2::client {

/**
 * @file Http2Response.hpp
 * @brief Pre-reservable HTTP/2 response container populated by StreamManager.
 */

/**
 * @class Http2Response
 * @brief Represents a decoded HTTP/2 response for a completed stream.
 *
 * @par ULL Memory Design:
 * Header strings and body payload bytes are stored in flat contiguous buffers
 * (@c m_headerArena and @c m_body) that are pre-reserved once by @c StreamManager::init()
 * and reused across streams via @ref reset() without freeing capacity, avoiding heap
 * allocations on the RX hot path. Header slices are tracked by integer offsets so views
 * remain valid even if an unusually large response grows the backing buffer.
 */
class Http2Response {
public:
    /**
     * @brief Maximum number of response headers recorded per stream.
     */
    static constexpr std::size_t kMaxHeaders = 64;

    std::int32_t streamId {-1};   ///< HTTP/2 stream identifier.
    int statusCode {0};           ///< Decoded HTTP status code from @c :status (e.g. 200).
    std::uint32_t errorCode {0};  ///< HTTP/2 stream close error code (@c 0 == @c NO_ERROR).

    /**
     * @brief Pre-allocates backing storage for headers and body on the cold startup path.
     *
     * @param[in] headerArenaBytes Initial byte capacity for concatenated header names/values.
     * @param[in] bodyBytes        Initial byte capacity for response payload bytes.
     */
    void reserve(std::size_t headerArenaBytes, std::size_t bodyBytes) {
        m_headerArena.reserve(headerArenaBytes);
        m_body.reserve(bodyBytes);
    }

    /**
     * @brief Resets response fields for stream slot reuse while preserving allocated buffer capacities.
     * @param[in] newStreamId Assigned stream ID for the new request.
     */
    void reset(std::int32_t newStreamId = -1) noexcept {
        streamId = newStreamId;
        statusCode = 0;
        errorCode = 0;
        m_headerCount = 0;
        m_headerArena.clear();
        m_body.clear();
    }

    /**
     * @brief Appends a decoded response header into the contiguous header arena.
     *
     * @param[in] name  Header field name.
     * @param[in] value Header field value.
     * @return @c true if stored; @c false if @ref kMaxHeaders was exceeded or allocation failed.
     */
    bool appendHeader(std::string_view name, std::string_view value) noexcept {
        if (m_headerCount >= kMaxHeaders) [[unlikely]] {
            return false;
        }

        try {
            const auto nameOffset = static_cast<std::uint32_t>(m_headerArena.size());
            m_headerArena.insert(m_headerArena.end(), name.begin(), name.end());

            const auto valueOffset = static_cast<std::uint32_t>(m_headerArena.size());
            m_headerArena.insert(m_headerArena.end(), value.begin(), value.end());

            m_headers[m_headerCount++] = HeaderSlice {
                nameOffset,
                static_cast<std::uint16_t>(name.size()),
                valueOffset,
                static_cast<std::uint16_t>(value.size())
            };
            return true;
        } catch (...) {
            return false;
        }
    }

    /**
     * @brief Appends a decoded @c DATA chunk into the contiguous response body buffer.
     *
     * @param[in] data Pointer to payload chunk bytes.
     * @param[in] size Number of bytes in @p data.
     * @return @c true on success; @c false on allocation failure.
     */
    bool appendBody(const std::byte* data, std::size_t size) noexcept {
        if (!data || size == 0) {
            return true;
        }

        try {
            const std::size_t oldSize = m_body.size();
            m_body.resize(oldSize + size);
            std::memcpy(m_body.data() + oldSize, data, size);
            return true;
        } catch (...) {
            return false;
        }
    }

    /**
     * @brief Returns the number of decoded non-pseudo response headers.
     */
    [[nodiscard]] std::size_t headerCount() const noexcept {
        return m_headerCount;
    }

    /**
     * @brief Retrieves the response header at index @p index as a non-owning view.
     * @param[in] index Header index in `[0, headerCount())`.
     * @return @ref Http2HeaderField view, or empty view if @p index is out of bounds.
     */
    [[nodiscard]] Http2HeaderField headerAt(std::size_t index) const noexcept {
        if (index >= m_headerCount) [[unlikely]] {
            return Http2HeaderField {};
        }
        const HeaderSlice& slice = m_headers[index];
        return Http2HeaderField {
            std::string_view(m_headerArena.data() + slice.nameOffset, slice.nameLen),
            std::string_view(m_headerArena.data() + slice.valueOffset, slice.valueLen)
        };
    }

    /**
     * @brief Looks up the first header value matching @p name (lowercase).
     * @param[in] name Lowercase header name to search for (e.g. "content-type").
     * @return Header value view if found, or empty @c std::string_view otherwise.
     */
    [[nodiscard]] std::string_view findHeader(std::string_view name) const noexcept {
        for (std::size_t i = 0; i < m_headerCount; ++i) {
            const Http2HeaderField hdr = headerAt(i);
            if (hdr.name == name) {
                return hdr.value;
            }
        }
        return {};
    }

    /**
     * @brief Returns a pointer to the contiguous response body bytes.
     */
    [[nodiscard]] const std::byte* bodyData() const noexcept {
        return m_body.data();
    }

    /**
     * @brief Returns the size of the response body in bytes.
     */
    [[nodiscard]] std::size_t bodySize() const noexcept {
        return m_body.size();
    }

    /**
     * @brief Returns the response body interpreted as a @c std::string_view.
     */
    [[nodiscard]] std::string_view bodyAsStringView() const noexcept {
        return std::string_view(reinterpret_cast<const char*>(m_body.data()), m_body.size());
    }

private:
    struct HeaderSlice {
        std::uint32_t nameOffset {0};
        std::uint16_t nameLen {0};
        std::uint32_t valueOffset {0};
        std::uint16_t valueLen {0};
    };

    std::array<HeaderSlice, kMaxHeaders> m_headers {};
    std::size_t m_headerCount {0};
    std::vector<char> m_headerArena {};
    std::vector<std::byte> m_body {};
};

} // namespace http2::client

#endif // HTTP2_CLIENT_HTTP2_RESPONSE_HPP_
