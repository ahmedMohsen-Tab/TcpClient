/**
 * @file tcpClient.cpp
 * @brief Implementation of the TcpClient class for ultra-low-latency TCP networking.
 */

#include "tcpClient.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <exception>
#include <netdb.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <sys/socket.h>

/**
 * @def CPU_PAUSE()
 * @brief Emits architecture-specific pause/yield instruction to avoid pipeline stall in spin-wait loops.
 */
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define CPU_PAUSE() _mm_pause()
#elif defined(__aarch64__)
#define CPU_PAUSE() asm volatile("yield" ::: "memory")
#else
#define CPU_PAUSE() ((void)0)
#endif

/**
 * @brief Initializes and establishes a TCP connection, tuning socket parameters and spawning the RX worker thread.
 *
 * @param[in] config Target configuration and low-latency socket parameters.
 * @param[in] callback Callback invoked when incoming data packets are read.
 * @param[in] userContext User-provided context passed back to @p callback.
 */
TcpClient::TcpClient(const TcpClientConfig& config,
                     ReceiveCallback callback) noexcept
    : m_callback(callback)
    , m_rxCpuCore(config.rxCpuCore)
    , m_spinPollRx(config.spinPollRx)
    , m_enableQuickAck(config.enableQuickAck) {
    initConnection(config);
}

TcpClient::TcpClient(const TcpClientConfig& config,
                     ContextReceiveCallback callback,
                     void* userContext) noexcept
    : m_contextCallback(callback)
    , m_userContext(userContext)
    , m_rxCpuCore(config.rxCpuCore)
    , m_spinPollRx(config.spinPollRx)
    , m_enableQuickAck(config.enableQuickAck) {
    initConnection(config);
}

void TcpClient::initConnection(const TcpClientConfig& config) noexcept {
    if (!config.isValid()) {
        return;
    }

    addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* addresses = nullptr;
    char port[6] {};
    std::snprintf(port, sizeof(port), "%u", static_cast<unsigned>(config.port));
    if (::getaddrinfo(config.host.c_str(), port, &hints, &addresses) != 0) {
        return;
    }

    for (auto* address = addresses; address; address = address->ai_next) {
        m_socket.reset(::socket(address->ai_family,
                                address->ai_socktype | SOCK_CLOEXEC,
                                address->ai_protocol));
        if (!m_socket) {
            continue;
        }

        //< we have multpile addresses, try to connect to each until one succeeds
        if (::connect(m_socket.get(), address->ai_addr, address->ai_addrlen) == 0) {
            break;
        }

        //< If failed to connect, close the socket and try the next address
        (void)m_socket.close();
    }

    ::freeaddrinfo(addresses);

    if (!m_socket) {
        return;
    }

    configureSocket(config);
    if (!m_socket) {
        return;
    }

    m_running.store(true, std::memory_order_release);
    m_ready.store(false, std::memory_order_relaxed);

    const int threadError = ::pthread_create(
        &m_ioThread, nullptr,
        [](void* self) noexcept -> void* {
            static_cast<TcpClient*>(self)->run();
            return nullptr;
        },
        this);

    m_threadStarted = (threadError == 0);
    if (!m_threadStarted) {
        (void)close();
        return;
    }

    if (config.rxCpuCore >= 0) {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(static_cast<std::size_t>(config.rxCpuCore), &cpuset);
        if (::pthread_setaffinity_np(m_ioThread, sizeof(cpu_set_t), &cpuset) != 0) {
            m_tuningReport.cpuAffinityConfigured = false;
        }
    }

    // Release receive thread now that thread state and tuning report are ready
    m_ready.store(true, std::memory_order_release);
}

/**
 * @brief Destructor. Shuts down and closes the socket, joining the RX thread.
 */
TcpClient::~TcpClient() {
    (void)close();
}

/**
 * @brief Tunes low-level socket options for Ultra-Low Latency (ULL).
 *
 * Configures:
 * 1. @c TCP_NODELAY: Disables Nagle's algorithm to eliminate packet coalescing delay.
 * 2. @c TCP_QUICKACK: Enforces immediate ACKs to eliminate delayed ACK roundtrip latency.
 * 3. @c SO_BUSY_POLL: Enables kernel busy-polling on network driver queues before thread context-switch.
 * 4. @c SO_RCVBUF / @c SO_SNDBUF: Sizes socket ring buffers to withstand packet micro-bursts without dropping.
 *
 * @param[in] config Configuration containing tuning parameters.
 */
void TcpClient::configureSocket(const TcpClientConfig& config) noexcept {
    const int fd = m_socket.get();
    const int enabled = 1;

    // 1. Disable Nagle's algorithm (mandatory for ULL)
    if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0) {
        (void)m_socket.close();
        return;
    }

    // 2. Enable immediate ACKs (optional tuning)
    if (config.enableQuickAck) {
        if (::setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &enabled, sizeof(enabled)) != 0) {
            m_tuningReport.quickAckConfigured = false;
        }
    }

    // 3. Kernel busy-polling on NIC RX queue before context switching (optional tuning)
    #ifdef SO_BUSY_POLL
    if (config.busyPollMicroseconds > 0) {
        if (::setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL,
                         &config.busyPollMicroseconds, sizeof(config.busyPollMicroseconds)) != 0) {
            m_tuningReport.busyPollConfigured = false;
        }
    }
    #else
    if (config.busyPollMicroseconds > 0) {
        m_tuningReport.busyPollConfigured = false;
    }
    #endif

    // 4. Expand socket ring buffers to prevent drops during micro-bursts (optional tuning)
    if (config.recvBufferBytes > 0) {
        if (::setsockopt(fd, SOL_SOCKET, SO_RCVBUF,
                         &config.recvBufferBytes, sizeof(config.recvBufferBytes)) != 0) {
            m_tuningReport.recvBufferConfigured = false;
        }
    }
    if (config.sendBufferBytes > 0) {
        if (::setsockopt(fd, SOL_SOCKET, SO_SNDBUF,
                         &config.sendBufferBytes, sizeof(config.sendBufferBytes)) != 0) {
            m_tuningReport.sendBufferConfigured = false;
        }
    }
}

/**
 * @brief Pins the calling RX thread to a dedicated CPU core using @c pthread_setaffinity_np.
 */
void TcpClient::configureThreadAffinity() const noexcept {
    if (m_rxCpuCore < 0) {
        return;
    }
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(static_cast<std::size_t>(m_rxCpuCore), &cpuset);
    (void)::pthread_setaffinity_np(::pthread_self(), sizeof(cpu_set_t), &cpuset);
}

/**
 * @brief Stops network traffic by marking @c m_running false and invoking @c shutdown on the socket.
 */
void TcpClient::stop() noexcept {
    if (true == m_running.exchange(false, std::memory_order_acq_rel)) {
        if (m_socket) {
            (void)::shutdown(m_socket.get(), SHUT_RDWR);
        }
    }
}

/**
 * @brief Shuts down the socket, joins the background worker thread, and closes the descriptor.
 *
 * @details If called from the background RX thread (e.g., from within @c ReceiveCallback),
 * only shutdown is initiated without attempting a self-join. The thread remains joinable so that
 * the owner thread can join and wait for this thread before destroying client resources.
 *
 * @return @c true if socket closed successfully, @c false otherwise.
 */
bool TcpClient::close() noexcept {
    stop();
    if (m_threadStarted) {
        if (::pthread_equal(::pthread_self(), m_ioThread)) {
            // Cannot join self from within the RX thread (e.g. called from callback).
            // Do NOT detach and do NOT clear m_threadStarted: keep the thread
            // joinable so that when the owner thread destroys the client or calls close(),
            // it can join m_ioThread and safely wait for this thread to terminate before
            // memory is freed (preventing use-after-free).
            return true;
        }

        if (::pthread_join(m_ioThread, nullptr) != 0) {
            std::terminate();
        }
        m_threadStarted = false;
    }
    return m_socket.close();
}

/**
 * @brief Transmits a contiguous buffer using @c send with @c MSG_NOSIGNAL.
 *
 * @param[in] data Pointer to the buffer.
 * @param[in] size Size of the buffer in bytes.
 * @return @c true if completely sent, @c false on error.
 */
bool TcpClient::send(const std::byte* data, std::size_t size) noexcept {
    if ((!data && size != 0) || !m_running.load(std::memory_order_relaxed)) [[unlikely]] {
        return false;
    }

    std::size_t sent = 0;
    while (sent < size) {
        const ssize_t count = ::send(m_socket.get(), data + sent, size - sent, MSG_NOSIGNAL);
        if (count > 0) [[likely]] {
            sent += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            CPU_PAUSE();
            continue;
        }
        stop();
        return false;
    }
    return true;
}

/**
 * @brief Transmits scatter-gather vectors using @c sendmsg with fallback for partial writes.
 *
 * @param[in] iov Pointer to array of @c iovec structures.
 * @param[in] iovcnt Count of entries in @p iov.
 * @return @c true if all buffers were successfully transmitted, @c false on failure.
 */
bool TcpClient::sendv(const iovec* iov, int iovcnt) noexcept {
    if ((!iov || iovcnt <= 0) || !m_running.load(std::memory_order_relaxed)) [[unlikely]] {
        return false;
    }

    // Fast path: try sending all vectors in a single syscall
    msghdr msg {};
    msg.msg_iov = const_cast<iovec*>(iov);
    msg.msg_iovlen = static_cast<std::size_t>(iovcnt);

    const int fd = m_socket.get();
    ssize_t count = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (count < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) [[unlikely]] {
        stop();
        return false;
    }

    // Calculate total bytes to verify if partial write occurred
    std::size_t totalBytes = 0;
    for (int i = 0; i < iovcnt; ++i) {
        totalBytes += iov[i].iov_len;
    }

    std::size_t sent = (count > 0) ? static_cast<std::size_t>(count) : 0;
    if (sent == totalBytes) [[likely]] {
        return true;
    }

    // Slow path fallback for partial scatter-gather write
    for (int i = 0; i < iovcnt; ++i) {
        if (sent >= iov[i].iov_len) {
            sent -= iov[i].iov_len;
            continue;
        }
        const auto* base = static_cast<const std::byte*>(iov[i].iov_base) + sent;
        const std::size_t remaining = iov[i].iov_len - sent;
        sent = 0;
        if (!send(base, remaining)) {
            return false;
        }
    }
    return true;
}

/**
 * @brief Worker thread loop continuously receiving incoming bytes from the socket.
 *
 * Handles CPU affinity, socket read polling (blocking or non-blocking spin-poll),
 * re-arming of @c TCP_QUICKACK, and dispatching to @c m_callback.
 */
void TcpClient::run() noexcept {
    // Hold the receive thread until constructor completes thread initialization and tuning
    while (!m_ready.load(std::memory_order_acquire)) {
        if (!m_running.load(std::memory_order_relaxed)) {
            return;
        }
        CPU_PAUSE();
    }

    configureThreadAffinity();

    alignas(64) std::array<std::byte, kRxBufferSize> buffer {};
    const int fd = m_socket.get();
    const int recvFlags = m_spinPollRx ? MSG_DONTWAIT : 0;
    const int enabled = 1;

    while (m_running.load(std::memory_order_relaxed)) {
        const ssize_t count = ::recv(fd, buffer.data(), buffer.size(), recvFlags);

        if (count > 0) [[likely]] {
            if (m_enableQuickAck) {
                (void)::setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &enabled, sizeof(enabled));
            }
            if (m_contextCallback) [[likely]] {
                m_contextCallback(m_userContext, buffer.data(), static_cast<std::size_t>(count));
            } else if (m_callback) {
                m_callback(buffer.data(), static_cast<std::size_t>(count));
            }
            if (!m_running.load(std::memory_order_relaxed)) {
                break;
            }
            continue;
        }

        if (count < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                CPU_PAUSE();
                continue;
            }
            if (errno == EINTR) {
                continue;
            }
        }

        // count == 0 (clean peer FIN) or unrecoverable socket error
        break;
    }

    stop();
}
