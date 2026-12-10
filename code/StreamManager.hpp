#ifndef HTTP2_CLIENT_STREAM_MANAGER_HPP_
#define HTTP2_CLIENT_STREAM_MANAGER_HPP_

#include "Http2Response.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace http2::client {

/**
 * @class StreamManager
 * @brief Demultiplexes incoming HTTP/2 stream events and routes completed responses to callers.
 *
 * @par Near-O(1) Indexing:
 * Client-initiated HTTP/2 stream IDs are strictly odd integers (@c 1, @c 3, @c 5, ...).
 * @c StreamManager starts at the home slot `(streamId >> 1) & (kMaxSlots - 1)` and takes the
 * next free slot when it is occupied (linear probing), so streams 256 IDs apart never collide.
 * This avoids @c std::unordered_map hashing, bucket pointer chasing, and per-stream allocations.
 */
class StreamManager final : public IHttp2EngineListener {
public:
    /**
     * @brief Direct C-style callback invoked when an HTTP/2 stream finishes receiving its response.
     *
     * @param[in] userContext Caller-provided opaque pointer registered with the request.
     * @param[in] response    Decoded HTTP/2 response (valid for the duration of the callback).
     */
    using ResponseCallback = void (*)(void* userContext, const Http2Response& response) noexcept;

    /**
     * @brief Number of pre-allocated concurrent stream slots (power of two >= max concurrent streams).
     */
    static constexpr std::size_t kMaxSlots = 256;

    /**
     * @brief Default pre-reserved header buffer capacity per stream slot (4 KiB).
     */
    static constexpr std::size_t kInitialHeaderReserveBytes = 4096;

    /**
     * @brief Default pre-reserved body buffer capacity per stream slot (16 KiB).
     */
    static constexpr std::size_t kInitialBodyReserveBytes = 16384;

    StreamManager() noexcept = default;
    ~StreamManager() noexcept override = default;

    StreamManager(const StreamManager&) = delete;
    StreamManager& operator=(const StreamManager&) = delete;
    StreamManager(StreamManager&&) = delete;
    StreamManager& operator=(StreamManager&&) = delete;

    /**
     * @brief Pre-allocates response header and body buffers across all @ref kMaxSlots slots.
     * @return @c true if pre-allocation succeeded; @c false on out-of-memory.
     */
    [[nodiscard]] bool init() noexcept;

    /**
     * @brief Registers a newly opened outbound client stream in O(1).
     *
     * @param[in] streamId    Positive odd stream ID returned by @ref IHttp2Engine::submitRequest.
     * @param[in] callback    Completion callback invoked when the stream closes.
     * @param[in] userContext Optional caller context forwarded to @p callback.
     * @return @c true if registered; @c false if @p streamId is invalid, already registered,
     *         or all @ref kMaxSlots slots are in use.
     */
    [[nodiscard]] bool registerStream(std::int32_t streamId,
                                      ResponseCallback callback,
                                      void* userContext = nullptr) noexcept;

    /**
     * @brief Handles a decoded response header field (invoked via @ref IHttp2EngineListener).
     */
    void onHeader(std::int32_t streamId,
                  std::string_view name,
                  std::string_view value) noexcept override;

    /**
     * @brief Handles a decoded @c DATA payload chunk (invoked via @ref IHttp2EngineListener).
     */
    void onDataChunk(std::int32_t streamId,
                     const std::byte* data,
                     std::size_t size) noexcept override;

    /**
     * @brief Finalizes the stream, invokes its @ref ResponseCallback, and frees the slot.
     */
    void onStreamClose(std::int32_t streamId,
                       std::uint32_t errorCode) noexcept override;

    /**
     * @brief Returns the number of currently in-flight client streams.
     */
    [[nodiscard]] std::size_t activeStreamCount() const noexcept {
        return m_activeCount;
    }

    /**
     * @brief Clears all active stream slots without releasing pre-reserved buffer capacities.
     */
    void clear() noexcept;

private:
    struct StreamSlot {
        std::int32_t activeStreamId {-1};
        ResponseCallback callback {nullptr};
        void* userContext {nullptr};
        Http2Response response {};
    };

    [[nodiscard]] StreamSlot* findActiveSlot(std::int32_t streamId) noexcept;

    std::array<StreamSlot, kMaxSlots> m_slots {}; ///< Direct-indexed pre-allocated stream table.
    std::size_t m_activeCount {0};                ///< Count of currently open streams.

    /// Largest distance (in slots) between any open stream and its home slot.
    /// Lookups only need to check this many slots past the home slot.
    std::size_t m_maxProbeDistance {0};
};

} // namespace http2::client

#endif // HTTP2_CLIENT_STREAM_MANAGER_HPP_
