#ifndef HTTP2_CLIENT_TCP_CLIENT_CONFIG_HPP_
#define HTTP2_CLIENT_TCP_CLIENT_CONFIG_HPP_

#include <cstdint>
#include <string>

namespace http2::client {

/**
 * @file TcpClientConfig.hpp
 * @brief Configuration parameters for the TcpClient.
 */

/**
 * @struct TcpClientConfig
 * @brief Encapsulates connection endpoint information and Ultra-Low-Latency (ULL) socket tuning options.
 *
 * @note All ULL tuning parameters (busy polling, quick ACK, and buffer sizing)
 * are best-effort optimizations. They may fail or be ignored by the OS/kernel without causing
 * the connection to fail (e.g. if the process lacks @c CAP_NET_ADMIN privileges).
 */
struct TcpClientConfig {
    /**
     * @brief Target server hostname or IP address (IPv4/IPv6).
     */
    std::string host {};

    /**
     * @brief Target server port number.
     */
    std::uint16_t port {0};

    /**
     * @brief Socket busy-poll time in microseconds (@c SO_BUSY_POLL).
     * @details Allows kernel network stack to poll the device queue directly before context switching.
     *          Set to 0 to disable busy polling.
     */
    int busyPollMicroseconds {50};

    /**
     * @brief Socket receive buffer size in bytes (@c SO_RCVBUF).
     * @details Default is 1 MB (1 << 20) to absorb micro-bursts and minimize packet drops.
     */
    int recvBufferBytes {1 << 20};

    /**
     * @brief Socket send buffer size in bytes (@c SO_SNDBUF).
     * @details Default is 1 MB (1 << 20) to prevent send starvation under high throughput.
     */
    int sendBufferBytes {1 << 20};

    /**
     * @brief Enables aggressive 100% CPU spin-polling on the RX thread.
     * @details When @c true, uses non-blocking @c MSG_DONTWAIT in a tight loop with CPU pause instructions.
     *          When @c false, falls back to standard blocking @c recv.
     */
    bool spinPollRx {false};

    /**
     * @brief Re-arms @c TCP_QUICKACK after each socket read.
     * @details Forces immediate TCP ACKs, preventing peer send delay caused by TCP delayed ACKs.
     */
    bool enableQuickAck {true};

    /**
     * @brief Validates that essential configuration parameters are set.
     * @return @c true if @p host is non-empty and @p port is non-zero; @c false otherwise.
     */
    [[nodiscard]] bool isValid() const noexcept {
        return !(host.empty() || port == 0);
    }
};

} // namespace http2::client

#endif // HTTP2_CLIENT_TCP_CLIENT_CONFIG_HPP_
