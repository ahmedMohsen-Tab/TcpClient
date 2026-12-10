#ifndef HTTP2_CLIENT_MOCK_HTTP2_CLIENT_HPP_
#define HTTP2_CLIENT_MOCK_HTTP2_CLIENT_HPP_

#include "IHttp2Client.hpp"

#include <gmock/gmock.h>

#include <cstddef>
#include <cstdint>

namespace http2::client {

/**
 * @file MockHttp2Client.hpp
 * @brief GoogleMock test double for IHttp2Client.
 */

class MockHttp2Client : public IHttp2Client {
public:
    ~MockHttp2Client() override = default;

    MOCK_METHOD(bool, connect, (), (noexcept, override));

    MOCK_METHOD(std::int32_t,
                sendRequest,
                (const Http2Request& request,
                 ResponseCallback callback,
                 void* userContext),
                (noexcept, override));

    MOCK_METHOD(bool, isConnected, (), (const, noexcept, override));

    MOCK_METHOD(std::size_t, activeStreams, (), (const, noexcept, override));

    MOCK_METHOD(bool, close, (), (noexcept, override));
};

} // namespace http2::client

#endif // HTTP2_CLIENT_MOCK_HTTP2_CLIENT_HPP_
