#ifndef HTTP2_CLIENT_CONFIG_HPP_
#define HTTP2_CLIENT_CONFIG_HPP_

#include "tcpConnection/TcpClientConfig.hpp"

#include <string>

namespace http2::client {

/**
 * @file Http2ClientConfig.hpp
 * @brief Configuration parameters for the Ultra-Low-Latency Http2Client.
 */

/**
 * @struct Http2ClientConfig
 * @brief Aggregates transport tuning parameters and HTTP/2 client defaults.
 */
struct Http2ClientConfig {
    /**
     * @brief Underlying TCP endpoint and ULL socket tuning settings.
     */
    TcpClientConfig tcpConfig {};

    /**
     * @brief Default @c :scheme pseudo-header used when @c Http2Request::scheme is empty.
     */
    std::string defaultScheme {"http"};

    /**
     * @brief Default @c :authority pseudo-header (e.g. "127.0.0.1:8080") used when
     *        @c Http2Request::authority is empty. Automatically populated from
     *        @c tcpConfig.host and @c tcpConfig.port if left empty.
     */
    std::string defaultAuthority {};

    /**
     * @brief Validates that the underlying TCP endpoint configuration is valid.
     * @return @c true if valid; @c false otherwise.
     */
    [[nodiscard]] bool isValid() const noexcept {
        return tcpConfig.isValid();
    }
};

} // namespace http2::client

#endif // HTTP2_CLIENT_CONFIG_HPP_
