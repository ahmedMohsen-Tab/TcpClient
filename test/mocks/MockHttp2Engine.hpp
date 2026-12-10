#ifndef HTTP2_CLIENT_MOCK_HTTP2_ENGINE_HPP_
#define HTTP2_CLIENT_MOCK_HTTP2_ENGINE_HPP_

#include "nghttp2/IHttp2Engine.hpp"

#include <gmock/gmock.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace http2::client {

/**
 * @file MockHttp2Engine.hpp
 * @brief GoogleMock implementations for IHttp2Engine and IHttp2EngineListener.
 */

/**
 * @class MockHttp2EngineListener
 * @brief GoogleMock test double for @ref IHttp2EngineListener.
 *
 * Useful for setting @c EXPECT_CALL expectations on decoded HTTP/2 stream events
 * emitted by @c NgHttp2Engine.
 */
class MockHttp2EngineListener : public IHttp2EngineListener {
public:
    ~MockHttp2EngineListener() override = default;

    MOCK_METHOD(void,
                onHeader,
                (std::int32_t streamId, std::string_view name, std::string_view value),
                (noexcept, override));

    MOCK_METHOD(void,
                onDataChunk,
                (std::int32_t streamId, const std::byte* data, std::size_t size),
                (noexcept, override));

    MOCK_METHOD(void,
                onStreamClose,
                (std::int32_t streamId, std::uint32_t errorCode),
                (noexcept, override));
};

/**
 * @class MockHttp2Engine
 * @brief GoogleMock test double for @ref IHttp2Engine.
 *
 * Isolates upper-layer client/gateway tests from the concrete @c NgHttp2Engine and
 * underlying @c nghttp2 C library.
 */
class MockHttp2Engine : public IHttp2Engine {
public:
    ~MockHttp2Engine() override = default;

    MOCK_METHOD(bool,
                init,
                (IHttp2EngineListener* listener),
                (noexcept, override));

    MOCK_METHOD(std::int32_t,
                submitRequest,
                (const Http2HeaderField* headers,
                 std::size_t headerCount,
                 const std::byte* body,
                 std::size_t bodySize),
                (noexcept, override));

    MOCK_METHOD(bool,
                feedData,
                (const std::byte* data, std::size_t size),
                (noexcept, override));

    MOCK_METHOD(std::size_t,
                popOutboundData,
                (const std::byte*& outData),
                (noexcept, override));

    MOCK_METHOD(bool,
                isAlive,
                (),
                (const, noexcept, override));
};

} // namespace http2::client

#endif // HTTP2_CLIENT_MOCK_HTTP2_ENGINE_HPP_
