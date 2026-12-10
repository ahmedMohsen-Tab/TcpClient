/**
 * @file StreamManager.cpp
 * @brief Implementation of the O(1) HTTP/2 StreamManager class.
 */

#include "StreamManager.hpp"

#include <algorithm>

namespace http2::client {

namespace {

/**
 * @brief Fast branch-minimal ASCII HTTP status code parser (e.g. "200" -> 200) without exceptions or locales.
 */
[[nodiscard]] constexpr int parseHttpStatusCode(std::string_view value) noexcept {
    if (value.size() != 3U) [[unlikely]] {
        int code = 0;
        for (const char ch : value) {
            if (ch < '0' || ch > '9') {
                return 0;
            }
            code = (code * 10) + (ch - '0');
        }
        return code;
    }

    const char c0 = value[0];
    const char c1 = value[1];
    const char c2 = value[2];
    if (c0 < '0' || c0 > '9' || c1 < '0' || c1 > '9' || c2 < '0' || c2 > '9') [[unlikely]] {
        return 0;
    }
    return ((c0 - '0') * 100) + ((c1 - '0') * 10) + (c2 - '0');
}

/**
 * @brief Computes the direct slot index for an odd client-initiated HTTP/2 stream ID.
 */
[[nodiscard]] constexpr std::size_t slotIndexFor(std::int32_t streamId) noexcept {
    return static_cast<std::size_t>(streamId >> 1) & (StreamManager::kMaxSlots - 1U);
}

} // namespace

bool StreamManager::init() noexcept {
    try {
        for (StreamSlot& slot : m_slots) {
            slot.activeStreamId = -1;
            slot.callback = nullptr;
            slot.userContext = nullptr;
            slot.response.reserve(kInitialHeaderReserveBytes, kInitialBodyReserveBytes);
            slot.response.reset(-1);
        }
        m_activeCount = 0;
        m_maxProbeDistance = 0;
        return true;
    } catch (...) {
        return false;
    }
}

bool StreamManager::registerStream(std::int32_t streamId,
                                   ResponseCallback callback,
                                   void* userContext) noexcept {
    if (streamId <= 0 || findActiveSlot(streamId) != nullptr) [[unlikely]] {
        return false; // Invalid or already registered.
    }

    // Linear probing: start at the stream's home slot and take the first free slot.
    const std::size_t home = slotIndexFor(streamId);
    for (std::size_t distance = 0; distance < kMaxSlots; ++distance) {
        StreamSlot& slot = m_slots[(home + distance) & (kMaxSlots - 1U)];
        if (slot.activeStreamId != -1) {
            continue;
        }

        slot.activeStreamId = streamId;
        slot.callback = callback;
        slot.userContext = userContext;
        slot.response.reset(streamId);
        ++m_activeCount;
        m_maxProbeDistance = std::max(m_maxProbeDistance, distance);
        return true;
    }
    return false; // All kMaxSlots slots are in use.
}

void StreamManager::onHeader(std::int32_t streamId,
                             std::string_view name,
                             std::string_view value) noexcept {
    StreamSlot* slot = findActiveSlot(streamId);
    if (!slot) [[unlikely]] {
        return;
    }

    if (name == ":status") {
        slot->response.statusCode = parseHttpStatusCode(value);
        return;
    }

    (void)slot->response.appendHeader(name, value);
}

void StreamManager::onDataChunk(std::int32_t streamId,
                                const std::byte* data,
                                std::size_t size) noexcept {
    StreamSlot* slot = findActiveSlot(streamId);
    if (!slot) [[unlikely]] {
        return;
    }

    (void)slot->response.appendBody(data, size);
}

void StreamManager::onStreamClose(std::int32_t streamId,
                                  std::uint32_t errorCode) noexcept {
    StreamSlot* slot = findActiveSlot(streamId);
    if (!slot) [[unlikely]] {
        return;
    }

    slot->response.errorCode = errorCode;

    const ResponseCallback cb = slot->callback;
    void* const ctx = slot->userContext;

    // Release ownership metadata and decrement active stream count.
    slot->activeStreamId = -1;
    slot->callback = nullptr;
    slot->userContext = nullptr;
    if (m_activeCount > 0) [[likely]] {
        --m_activeCount;
    }
    if (m_activeCount == 0) {
        m_maxProbeDistance = 0; // No open streams: lookups go back to checking one slot.
    }

    if (cb) [[likely]] {
        cb(ctx, slot->response);
    }
}

void StreamManager::clear() noexcept {
    for (StreamSlot& slot : m_slots) {
        slot.activeStreamId = -1;
        slot.callback = nullptr;
        slot.userContext = nullptr;
        slot.response.reset(-1);
    }
    m_activeCount = 0;
    m_maxProbeDistance = 0;
}

StreamManager::StreamSlot* StreamManager::findActiveSlot(std::int32_t streamId) noexcept {
    if (streamId <= 0) [[unlikely]] {
        return nullptr;
    }

    // Do not stop at an empty slot: a stream between this one and its home slot may have closed.
    const std::size_t home = slotIndexFor(streamId);
    for (std::size_t distance = 0; distance <= m_maxProbeDistance; ++distance) {
        StreamSlot& slot = m_slots[(home + distance) & (kMaxSlots - 1U)];
        if (slot.activeStreamId == streamId) {
            return &slot;
        }
    }
    return nullptr;
}

} // namespace http2::client
