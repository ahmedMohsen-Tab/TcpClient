#ifndef TCP_CLIENT_HPP_
#define TCP_CLIENT_HPP_

#include "UniqueFd.hpp"
#include "TcpClientConfig.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <pthread.h>
#include <string>
#include <sys/uio.h>

/**
 * @file tcpClient.hpp
 * @brief High-performance, Ultra-Low-Latency (ULL) TCP client.
 */

/**
 * @class TcpClient
 * @brief Ultra-low-latency TCP client optimized for high-frequency messaging.
 *
 * @par Threading Model (Single-Owner Rule):
 * This class follows a strict **Single-Owner / Single-Producer** model for ultra-low latency:
 * - **TX & Lifecycle (Single-Threaded):** All invocations of @ref send, @ref sendv, @ref close,
 *   and destruction (@c ~TcpClient) **MUST** be performed by a single owner thread, or be
 *   externally synchronized. Calling @c send() concurrently from multiple threads or overlapping
 *   @c send() with @c close() across threads is strictly prohibited and leads to undefined behavior
 *   (file descriptor reuse race and byte interleaving).
 * - **RX (Dedicated Thread):** Exactly one internal background thread is spawned exclusively to
 *   poll/read incoming data from the socket and invoke the user-supplied @c ReceiveCallback.
 *
 * @par Design Features:
 * - Direct C-style callback function pointer to eliminate @c std::function heap/virtual dispatch overhead.
 * - Dedicated background I/O thread with optional CPU core affinity (@c pthread_setaffinity_np).
 * - Scatter-gather transmission (@c sendmsg) for zero-copy framed protocol packets.
 * - Kernel busy polling (@c SO_BUSY_POLL) and immediate ACKs (@c TCP_QUICKACK).
 * - Cache line alignment (@c alignas(64)) on atomic running flag to prevent false sharing.
 * - Move and copy operations are deleted to enforce strict resource ownership and threading safety.
 */
/**
 * @struct TuningReport
 * @brief Records whether requested low-latency socket and thread tuning succeeded.
 */
struct TuningReport {
    bool quickAckConfigured {true};
    bool busyPollConfigured {true};
    bool recvBufferConfigured {true};
    bool sendBufferConfigured {true};
    bool cpuAffinityConfigured {true};

    /**
     * @brief Checks if all requested tuning options were successfully applied.
     */
    [[nodiscard]] bool allSuccessful() const noexcept {
        return quickAckConfigured && busyPollConfigured &&
               recvBufferConfigured && sendBufferConfigured &&
               cpuAffinityConfigured;
    }
};

class TcpClient final {
public:
    /**
     * @brief Type alias for the incoming data reception callback.
     *
     * @param[in] data Pointer to the contiguous buffer holding received bytes.
     * @param[in] size Size of the received data in bytes.
     *
     * @note Executed on the internal background RX thread. Handlers should be non-blocking
     *       and exception-free (@c noexcept) to preserve low-latency characteristics.
     * @note Invoking @c close() from within this callback safely requests connection shutdown
     *       and breaks the receive loop without deadlocking. The thread remains joinable so the
     *       owner thread can wait for complete termination during destruction.
     * @warning Destroying the @c TcpClient instance (e.g. via @c delete or resetting a managing smart pointer)
     *          from within this callback is strictly prohibited as it destroys the executing object.
     */
    using ReceiveCallback = void (*)(const std::byte* data, std::size_t size) noexcept;

    /**
     * @brief Context-aware callback signature avoiding global state when routing RX bytes to an owner object.
     *
     * @param[in] userContext Caller-provided opaque context pointer.
     * @param[in] data        Pointer to the contiguous buffer holding received bytes.
     * @param[in] size        Size of the received data in bytes.
     */
    using ContextReceiveCallback = void (*)(void* userContext,
                                            const std::byte* data,
                                            std::size_t size) noexcept;

    /**
     * @brief Constructs and establishes the TCP connection based on the provided configuration.
     *
     * Resolves the target endpoint via @c getaddrinfo, creates a socket, connects to the peer,
     * tunes socket options according to @p config, and spawns the background RX thread.
     *
     * @param[in] config Connection settings and latency-tuning parameters.
     * @param[in] callback Function pointer called whenever network data arrives.
     */
    explicit TcpClient(const TcpClientConfig& config,
                       ReceiveCallback callback) noexcept;

    /**
     * @brief Constructs and establishes the TCP connection with a context-aware RX callback.
     *
     * @param[in] config      Connection settings and latency-tuning parameters.
     * @param[in] callback    Context-aware function pointer called whenever network data arrives.
     * @param[in] userContext Opaque pointer forwarded to @p callback on every read.
     */
    explicit TcpClient(const TcpClientConfig& config,
                       ContextReceiveCallback callback,
                       void* userContext) noexcept;

    /**
     * @brief Destructor. Gracefully shuts down connection and joins the background RX thread.
     *
     * @warning Must never be invoked from within @ref ReceiveCallback.
     */
    ~TcpClient();

    TcpClient(const TcpClient&) = delete;
    TcpClient& operator=(const TcpClient&) = delete;
    TcpClient(TcpClient&&) = delete;
    TcpClient& operator=(TcpClient&&) = delete;

    /**
     * @brief Transmits a contiguous buffer over the TCP connection.
     *
     * Uses @c MSG_NOSIGNAL to prevent @c SIGPIPE signals upon socket disconnection.
     * In the event of transient errors (@c EAGAIN, @c EWOULDBLOCK, @c EINTR), yields/pauses the CPU and retries
     * until all bytes are transmitted or an unrecoverable error occurs.
     *
     * @param[in] data Pointer to the contiguous byte buffer to transmit.
     * @param[in] size Number of bytes to send.
     * @return @c true if all bytes were successfully sent; @c false if sending failed or connection was lost.
     *
     * @warning Must be called from the designated single owner thread. Not thread-safe for concurrent sends.
     *          Must never overlap with @ref close or object destruction.
     */
    [[nodiscard]] bool send(const std::byte* data, std::size_t size) noexcept;

    /**
     * @brief Transmits multiple non-contiguous buffers via zero-copy scatter-gather I/O.
     *
     * Attempts a single @c sendmsg system call containing all vectors in @p iov (e.g. protocol header + payload).
     * If a partial write occurs, falls back to transmitting remaining buffers via @ref send.
     *
     * @param[in] iov Pointer to an array of @c iovec structures describing the buffers.
     * @param[in] iovcnt Number of @c iovec entries in the array.
     * @return @c true if all vector contents were successfully sent; @c false on failure.
     *
     * @warning Must be called from the designated single owner thread. Not thread-safe for concurrent sends.
     *          Must never overlap with @ref close or object destruction.
     */
    [[nodiscard]] bool sendv(const iovec* iov, int iovcnt) noexcept;

    /**
     * @brief Queries whether the client is actively connected and the RX thread is running.
     * @return @c true if connected; @c false otherwise.
     */
    [[nodiscard]] bool isConnected() const noexcept {
        return m_running.load(std::memory_order_acquire);
    }

    /**
     * @brief Reports the status of optional socket and thread tuning configurations.
     * @return A @c TuningReport indicating whether each optional tuning parameter succeeded.
     */
    [[nodiscard]] TuningReport tuningReport() const noexcept {
        return m_tuningReport;
    }

    /**
     * @brief Terminates the connection and stops the background RX thread.
     *
     * Performs socket shutdown (@c SHUT_RDWR), joins the background RX thread,
     * and closes the underlying socket descriptor.
     *
     * @return @c true if the socket was cleanly closed; @c false otherwise.
     *
     * @note If called from within @ref ReceiveCallback, self-join is avoided by requesting
     *       shutdown and keeping the thread joinable so the owner thread can join it upon cleanup.
     * @warning Must not overlap with concurrent calls to @ref send or @ref sendv.
     */
    bool close() noexcept;

private:
    /**
     * @brief Size of the per-thread RX buffer (64 KB), sized to fit within typical L2 CPU cache.
     */
    static constexpr std::size_t kRxBufferSize = 64 * 1024;

    /**
     * @brief Resolves endpoint, connects socket, applies ULL tuning, and spawns the RX thread.
     */
    void initConnection(const TcpClientConfig& config) noexcept;

    /**
     * @brief Applies low-latency socket options (TCP_NODELAY, TCP_QUICKACK, SO_BUSY_POLL, buffer sizes).
     * @param[in] config Configuration settings containing tuning flags and sizes.
     */
    void configureSocket(const TcpClientConfig& config) noexcept;

    /**
     * @brief Sets CPU affinity for the background RX thread if configured.
     */
    void configureThreadAffinity() const noexcept;

    /**
     * @brief Internal shutdown flag trigger that wakes up blocking/polling socket calls.
     */
    void stop() noexcept;

    /**
     * @brief Main processing loop executed on the dedicated background RX thread.
     */
    void run() noexcept;

private:
    ReceiveCallback m_callback {nullptr};               ///< Stateless user data reception callback.
    ContextReceiveCallback m_contextCallback {nullptr}; ///< Context-aware user data reception callback.
    void* m_userContext {nullptr};                      ///< Opaque caller context for @ref m_contextCallback.
    UniqueFd m_socket {};                               ///< RAII-managed socket descriptor.

    int m_rxCpuCore {-1};                 ///< Dedicated CPU core ID for RX thread affinity (-1 to disable).
    bool m_spinPollRx {false};            ///< Flag enabling non-blocking spin-polling on receive.
    bool m_enableQuickAck {true};         ///< Flag re-arming TCP_QUICKACK after each read.
    TuningReport m_tuningReport {};       ///< Detailed status of applied tuning parameters.

    pthread_t m_ioThread {};              ///< Background I/O thread handle.
    bool m_threadStarted {false};         ///< Tracks whether the background thread was successfully spawned.
    std::atomic<bool> m_ready {false};    ///< Startup barrier flag to prevent early-callback race.

    /**
     * @brief Atomic connection status flag, cacheline-aligned to prevent false sharing.
     */
    alignas(64) std::atomic<bool> m_running {false};
};

#endif // TCP_CLIENT_HPP_