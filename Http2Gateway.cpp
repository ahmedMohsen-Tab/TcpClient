/**
 * @file Http2Gateway.cpp
 * @brief Implementation of the lock-free Ultra-Low-Latency Http2Gateway class.
 */

#include "Http2Gateway.hpp"

#include <cstring>
#include <exception>
#include <new>
#include <sched.h>
#include <utility>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define GATEWAY_CPU_PAUSE() _mm_pause()
#elif defined(__aarch64__)
#define GATEWAY_CPU_PAUSE() asm volatile("yield" ::: "memory")
#else
#define GATEWAY_CPU_PAUSE() ((void)0)
#endif

/**
 * @struct Http2Gateway::QueueSlot
 * @brief Cache-line-aligned lock-free sequence ring entry with inline storage for zero-malloc enqueuing.
 */
struct alignas(64) 
Http2Gateway::QueueSlot {
    std::atomic<std::size_t> sequence {0}; ///< Vyukov MPSC sequence number synchronizing producers & consumer.
    bool valid {false};                    ///< Marks whether slot holds a valid request to transmit.
    ResponseCallback callback {nullptr};   ///< Response completion callback.
    void* userContext {nullptr};           ///< Caller context passed to @ref callback.
    Http2Request request {};               ///< Rebound request pointing into this slot's inline buffers.

    char headerArena[kSlotHeaderArenaBytes] {};      ///< Pre-allocated inline string storage.
    std::byte inlineBody[kSlotInlineBodyBytes] {};   ///< Pre-allocated inline body storage (<= 4 KiB).
    std::vector<std::byte> overflowBody {};          ///< Cold fallback only if payload exceeds 4 KiB.

    /**
     * @brief Copies @p src strings and body into this slot's owned buffers so caller temporaries can expire.
     */
    [[nodiscard]] bool populate(const Http2Request& src,
                                ResponseCallback cb,
                                void* ctx) noexcept {
        if (src.method.empty() || src.path.empty() ||
            src.headerCount > Http2Request::kMaxCustomHeaders ||
            (src.bodySize > 0 && !src.body)) [[unlikely]] {
            return false;
        }

        std::size_t arenaOffset = 0;
        auto copyString = [&](std::string_view input, std::string_view& outView) noexcept -> bool {
            if (input.empty()) {
                outView = {};
                return true;
            }
            if (arenaOffset + input.size() > sizeof(headerArena)) [[unlikely]] {
                return false;
            }
            char* dst = headerArena + arenaOffset;
            std::memcpy(dst, input.data(), input.size());
            arenaOffset += input.size();
            outView = std::string_view(dst, input.size());
            return true;
        };

        request = Http2Request {};
        if (!copyString(src.method, request.method) ||
            !copyString(src.path, request.path) ||
            !copyString(src.scheme, request.scheme) ||
            !copyString(src.authority, request.authority)) [[unlikely]] {
            return false;
        }

        for (std::size_t i = 0; i < src.headerCount; ++i) {
            std::string_view nameView {};
            std::string_view valView {};
            if (!copyString(src.headers[i].name, nameView) ||
                !copyString(src.headers[i].value, valView)) [[unlikely]] {
                return false;
            }
            request.headers[i] = Http2HeaderField {nameView, valView};
        }
        request.headerCount = src.headerCount;

        if (src.bodySize == 0) {
            request.body = nullptr;
            request.bodySize = 0;
        } else if (src.bodySize <= sizeof(inlineBody)) [[likely]] {
            std::memcpy(inlineBody, src.body, src.bodySize);
            request.body = inlineBody;
            request.bodySize = src.bodySize;
        } else {
            try {
                overflowBody.assign(src.body, src.body + src.bodySize);
                request.body = overflowBody.data();
                request.bodySize = overflowBody.size();
            } catch (...) {
                return false;
            }
        }

        callback = cb;
        userContext = ctx;
        return true;
    }

    void resetOverflow() noexcept {
        if (!overflowBody.empty()) [[unlikely]] {
            overflowBody.clear();
        }
    }
};

Http2Gateway::Http2Gateway(Http2GatewayConfig config) noexcept
    : m_config(std::move(config))
    , m_client(m_config.clientConfig) {
}

Http2Gateway::Http2Gateway(Http2ClientConfig clientConfig) noexcept
    : m_config(Http2GatewayConfig {std::move(clientConfig), 256U, -1})
    , m_client(m_config.clientConfig) {
}

Http2Gateway::~Http2Gateway() noexcept {
    (void)stop();
    destroyQueue();
}

bool Http2Gateway::start() noexcept {
    if (m_running.load(std::memory_order_acquire)) {
        return true;
    }

    const std::size_t cap = m_config.requestQueueCapacity;
    if (cap < 16U || (cap & (cap - 1U)) != 0U) {
        return false;
    }

    (void)stop();

    if (!initQueue(cap)) {
        return false;
    }

    if (!m_client.connect()) {
        return false;
    }

    m_running.store(true, std::memory_order_release);

    const int threadErr = ::pthread_create(
        &m_workerThread,
        nullptr,
        [](void* self) noexcept -> void* {
            static_cast<Http2Gateway*>(self)->workerLoop();
            return nullptr;
        },
        this);

    if (threadErr != 0) {
        m_running.store(false, std::memory_order_release);
        (void)m_client.close();
        return false;
    }

    m_threadStarted = true;
    return true;
}

bool Http2Gateway::send(const Http2Request& request,
                        ResponseCallback callback,
                        void* userContext) noexcept {
    if (!m_running.load(std::memory_order_relaxed) || !m_ring) [[unlikely]] {
        return false;
    }

    std::size_t pos = m_enqueuePos.load(std::memory_order_relaxed);
    QueueSlot* slot = nullptr;

    for (;;) {
        slot = &m_ring[pos & m_ringMask];
        const std::size_t seq = slot->sequence.load(std::memory_order_acquire);
        const auto diff = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);

        if (diff == 0) [[likely]] {
            if (m_enqueuePos.compare_exchange_weak(
                    pos, pos + 1U, std::memory_order_relaxed, std::memory_order_relaxed)) [[likely]] {
                break;
            }
        } else if (diff < 0) {
            // Queue is currently at full capacity.
            return false;
        } else {
            pos = m_enqueuePos.load(std::memory_order_relaxed);
        }
    }

    const bool ok = slot->populate(request, callback, userContext);
    slot->valid = ok;

    // Publish slot to the worker while-loop with release semantics.
    slot->sequence.store(pos + 1U, std::memory_order_release);
    return ok;
}

bool Http2Gateway::stop() noexcept {
    m_running.store(false, std::memory_order_release);

    if (m_threadStarted) {
        if (!::pthread_equal(::pthread_self(), m_workerThread)) {
            if (::pthread_join(m_workerThread, nullptr) != 0) {
                std::terminate();
            }
            m_threadStarted = false;
        }
    }

    return m_client.close();
}

bool Http2Gateway::initQueue(std::size_t capacity) noexcept {
    if (!m_ring || m_ringCapacity != capacity) {
        destroyQueue();
        m_ring = new (std::nothrow) QueueSlot[capacity];
        if (!m_ring) {
            return false;
        }
        m_ringCapacity = capacity;
        m_ringMask = capacity - 1U;
    }

    for (std::size_t i = 0; i < capacity; ++i) {
        m_ring[i].valid = false;
        m_ring[i].callback = nullptr;
        m_ring[i].userContext = nullptr;
        m_ring[i].resetOverflow();
        m_ring[i].sequence.store(i, std::memory_order_relaxed);
    }

    m_enqueuePos.store(0, std::memory_order_relaxed);
    m_dequeuePos = 0;
    return true;
}

void Http2Gateway::destroyQueue() noexcept {
    delete[] m_ring;
    m_ring = nullptr;
    m_ringCapacity = 0;
    m_ringMask = 0;
}

void Http2Gateway::configureWorkerAffinity() const noexcept {
    if (m_config.workerCpuCore < 0) {
        return;
    }
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(static_cast<std::size_t>(m_config.workerCpuCore), &cpuset);
    (void)::pthread_setaffinity_np(::pthread_self(), sizeof(cpu_set_t), &cpuset);
}

void Http2Gateway::workerLoop() noexcept {
    configureWorkerAffinity();

    while (m_running.load(std::memory_order_relaxed)) {
        bool didWork = false;

        // Drain all ready outbound requests from the queue and transmit directly.
        for (;;) {
            QueueSlot& slot = m_ring[m_dequeuePos & m_ringMask];
            const std::size_t seq = slot.sequence.load(std::memory_order_acquire);
            if (seq != (m_dequeuePos + 1U)) {
                break;
            }

            if (slot.valid) [[likely]] {
                (void)m_client.sendRequest(slot.request, slot.callback, slot.userContext);
                slot.valid = false;
            }
            slot.resetOverflow();

            // Mark slot free for future wrap-around producers.
            slot.sequence.store(m_dequeuePos + m_ringCapacity, std::memory_order_release);
            ++m_dequeuePos;
            didWork = true;
        }

        // Poll inbound HTTP/2 frames and flush any pending control ACKs.
        if (!m_client.poll()) [[unlikely]] {
            m_running.store(false, std::memory_order_release);
            break;
        }

        if (!didWork) {
            GATEWAY_CPU_PAUSE();
        }
    }
}
