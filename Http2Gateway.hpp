#ifndef HTTP2_GATEWAY_HPP_
#define HTTP2_GATEWAY_HPP_

#include "Http2Client.hpp"
#include "Http2ClientConfig.hpp"
#include "Http2Request.hpp"
#include "Http2Response.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <pthread.h>

/**
 * @file Http2Gateway.hpp
 * @brief Lock-free asynchronous HTTP/2 request gateway owning Http2Client and a dedicated TX/RX poll loop.
 */

/**
 * @struct Http2GatewayConfig
 * @brief Configuration for @ref Http2Gateway including client settings, queue depth, and CPU pinning.
 */
struct Http2GatewayConfig {
    /**
     * @brief Underlying HTTP/2 and TCP client configuration.
     */
    Http2ClientConfig clientConfig {};

    /**
     * @brief Capacity of the lock-free outbound request ring queue (must be a power of two >= 16).
     */
    std::size_t requestQueueCapacity {256};

    /**
     * @brief Dedicated CPU core ID for pinning the gateway worker loop thread (-1 to disable).
     */
    int workerCpuCore {-1};
};

/**
 * @class Http2Gateway
 * @brief High-throughput, Ultra-Low-Latency HTTP/2 gateway decoupling callers via a lock-free request queue.
 *
 * @par Architecture & Threading Model:
 * - **Lifecycle (@ref start / @ref stop):** Initializes and connects @ref Http2Client, pre-faults the
 *   outbound request ring queue, and spawns a dedicated worker thread running an active loop.
 * - **Producer Path (@ref send):** Callers enqueue @ref Http2Request messages into a bounded lock-free
 *   Multi-Producer / Single-Consumer (MPSC) sequence ring queue. Each slot owns inline header and payload
 *   storage so callers may safely pass stack-temporary requests with zero heap allocations on the hot path.
 * - **Gateway Worker Loop (`while` loop):** Continuously checks the outbound queue; whenever a queued
 *   request is ready, transmits it immediately via @c Http2Client::sendRequest(), while simultaneously
 *   draining inbound HTTP/2 responses via @c Http2Client::poll().
 */
class Http2Gateway final {
public:
    /**
     * @brief Callback invoked on the gateway worker thread when a response stream completes.
     */
    using ResponseCallback = Http2Client::ResponseCallback;

    /**
     * @brief Inline character buffer capacity per queue slot for request strings/headers (2 KiB).
     */
    static constexpr std::size_t kSlotHeaderArenaBytes = 2048;

    /**
     * @brief Inline payload capacity per queue slot avoiding heap allocation for bodies <= 4 KiB.
     */
    static constexpr std::size_t kSlotInlineBodyBytes = 4096;

    /**
     * @brief Internal lock-free ring slot structure (defined in @c Http2Gateway.cpp).
     */
    struct QueueSlot;

    /**
     * @brief Constructs an unstarted gateway from full gateway configuration.
     * @param[in] config Gateway, HTTP/2 client, queue, and thread affinity settings.
     */
    explicit Http2Gateway(Http2GatewayConfig config) noexcept;

    /**
     * @brief Convenience constructor accepting @ref Http2ClientConfig with default queue settings.
     * @param[in] clientConfig Underlying HTTP/2 and TCP configuration.
     */
    explicit Http2Gateway(Http2ClientConfig clientConfig) noexcept;

    /**
     * @brief Destructor. Stops the worker loop, joins the worker thread, and closes @ref Http2Client.
     */
    ~Http2Gateway() noexcept;

    Http2Gateway(const Http2Gateway&) = delete;
    Http2Gateway& operator=(const Http2Gateway&) = delete;
    Http2Gateway(Http2Gateway&&) = delete;
    Http2Gateway& operator=(Http2Gateway&&) = delete;

    /**
     * @brief Initializes the lock-free request queue, connects @ref Http2Client, and starts the
     *        dedicated gateway worker thread.
     *
     * @return @c true if connected and worker loop started; @c false on failure.
     */
    [[nodiscard]] bool start() noexcept;

    /**
     * @brief Enqueues an outbound HTTP/2 request for immediate transmission by the worker loop.
     *
     * Thread-safe and lock-free: safe to invoke concurrently from one or multiple producer threads.
     * Copies request strings and payload into pre-allocated slot storage so @p request does not
     * need to outlive this call.
     *
     * @param[in] request     HTTP/2 request to enqueue.
     * @param[in] callback    Optional completion callback invoked when the response arrives.
     * @param[in] userContext Optional caller context passed to @p callback.
     * @return @c true if enqueued; @c false if the gateway is stopped, queue is full, or @p request is invalid.
     */
    [[nodiscard]] bool send(const Http2Request& request,
                            ResponseCallback callback = nullptr,
                            void* userContext = nullptr) noexcept;

    /**
     * @brief Queries whether the gateway worker loop and underlying HTTP/2 connection are active.
     */
    [[nodiscard]] bool isRunning() const noexcept {
        return m_running.load(std::memory_order_acquire);
    }

    /**
     * @brief Stops the gateway worker loop, joins the worker thread, and closes @ref Http2Client.
     * @return @c true if closed cleanly; @c false otherwise.
     */
    bool stop() noexcept;

private:
    [[nodiscard]] bool initQueue(std::size_t capacity) noexcept;
    void destroyQueue() noexcept;
    void configureWorkerAffinity() const noexcept;
    void workerLoop() noexcept;

private:
    Http2GatewayConfig m_config {};
    Http2Client m_client;

    QueueSlot* m_ring {nullptr};
    std::size_t m_ringCapacity {0};
    std::size_t m_ringMask {0};

    alignas(64) std::atomic<std::size_t> m_enqueuePos {0}; ///< Lock-free producer claim cursor.
    alignas(64) std::size_t m_dequeuePos {0};              ///< Single-consumer cursor (worker thread only).
    alignas(64) std::atomic<bool> m_running {false};       ///< Active flag driving the worker while loop.

    pthread_t m_workerThread {};
    bool m_threadStarted {false};
};

#endif // HTTP2_GATEWAY_HPP_
