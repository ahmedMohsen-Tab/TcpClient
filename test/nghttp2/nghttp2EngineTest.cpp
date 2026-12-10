/**
 * @file nghttp2EngineTest.cpp
 * @brief Unit tests for NgHttp2Engine verifying lifecycle, guards, framing, multiplexing, and fragmentation.
 */

#include "nghttp2/nghttp2EngineTest.hpp"
#include "mocks/MockHttp2Engine.hpp"

#include <array>
#include <string>
#include <vector>

using namespace http2::client;

namespace {

constexpr std::array<Http2HeaderField, 4> makeDefaultGetHeaders(std::string_view path = "/health") {
    return {{
        {":method", "GET"},
        {":path", path},
        {":scheme", "http"},
        {":authority", "localhost:8080"},
    }};
}

} // namespace

TEST_F(NgHttp2EngineTest, UninitializedStateRejectsAllOperations) {
    EXPECT_FALSE(engine.isAlive());
    EXPECT_EQ(engine.listener(), nullptr);

    const auto headers = makeDefaultGetHeaders();
    EXPECT_EQ(engine.submitRequest(headers.data(), headers.size()), -1);

    const std::byte sample {0x00};
    EXPECT_FALSE(engine.feedData(&sample, 1));

    const std::byte* outData = reinterpret_cast<const std::byte*>(0x1);
    EXPECT_EQ(engine.popOutboundData(outData), 0U);
    EXPECT_EQ(outData, nullptr);
}

TEST_F(NgHttp2EngineTest, InitFailsWhenListenerIsNull) {
    EXPECT_FALSE(engine.init(nullptr));
    EXPECT_FALSE(engine.isAlive());
    EXPECT_EQ(engine.listener(), nullptr);
}

TEST_F(NgHttp2EngineTest, InitEmitsClientConnectionPrefaceAndSettings) {
    ASSERT_TRUE(engine.init(&listener));
    EXPECT_TRUE(engine.isAlive());
    EXPECT_EQ(engine.listener(), &listener);

    const std::byte* out = nullptr;
    const std::size_t len = engine.popOutboundData(out);

    //< a 24-byte magic string + 21-byte SETTINGS frame is sent only once per TCP connection (inside init() / Http2Client::connect()), 
    // never again for subsequent requests!
    constexpr std::string_view kHttp2Magic = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"; //< 24 Byte 
    ASSERT_GE(len, kHttp2Magic.size());
    ASSERT_NE(out, nullptr);

    const std::string_view prefix(reinterpret_cast<const char*>(out), kHttp2Magic.size());
    EXPECT_EQ(prefix, kHttp2Magic);
}

TEST_F(NgHttp2EngineTest, SubmitRequestValidatesArguments) {
    ASSERT_TRUE(engine.init(&listener));
    const auto headers = makeDefaultGetHeaders();

    EXPECT_EQ(engine.submitRequest(nullptr, headers.size()), -1);
    EXPECT_EQ(engine.submitRequest(headers.data(), 0), -1);
    EXPECT_EQ(engine.submitRequest(headers.data(), headers.size(), nullptr, 16), -1);
}

TEST_F(NgHttp2EngineTest, AssignsSequentialOddClientStreamIds) {
    ASSERT_TRUE(engine.init(&listener));
    const auto headers = makeDefaultGetHeaders();

    EXPECT_EQ(engine.submitRequest(headers.data(), headers.size()), 1);
    EXPECT_EQ(engine.submitRequest(headers.data(), headers.size()), 3);
    EXPECT_EQ(engine.submitRequest(headers.data(), headers.size()), 5);
}

TEST_F(NgHttp2EngineTest, GetRoundTripDecodesResponseHeadersAndBody) {
    ASSERT_TRUE(engine.init(&listener));
    server.nextResponse.status = "200";
    server.nextResponse.extraHeaders = {
        {"content-type", "application/json"},
        {"x-service", "matching-engine"}
    };
    server.nextResponse.body = R"({"healthy":true})";

    const auto headers = makeDefaultGetHeaders("/api/v1/health");
    const std::int32_t streamId = engine.submitRequest(headers.data(), headers.size());
    ASSERT_EQ(streamId, 1);

    exchangeFrames();

    ASSERT_TRUE(listener.streams.contains(1));
    const RecordedStreamEvents& ev = listener.streams.at(1);
    EXPECT_TRUE(ev.closed);
    EXPECT_EQ(ev.errorCode, 0U);
    EXPECT_EQ(ev.findHeader(":status"), "200");
    EXPECT_EQ(ev.findHeader("content-type"), "application/json");
    EXPECT_EQ(ev.findHeader("x-service"), "matching-engine");
    EXPECT_EQ(ev.body, R"({"healthy":true})");
}

TEST_F(NgHttp2EngineTest, PostRequestCopiesBodySafelyAndStreamsToServer) {
    ASSERT_TRUE(engine.init(&listener));
    server.nextResponse.status = "201";
    server.nextResponse.echoRequestBody = true;

    std::int32_t streamId = -1;
    const std::string expectedPayload = R"({"symbol":"BTC-USD","side":"BUY","qty":25})";

    {
        // Allocate temporary payload inside inner scope to verify engine owns a safe copy.
        std::string transientPayload = expectedPayload;
        const std::array<Http2HeaderField, 5> postHeaders {{
            {":method", "POST"},
            {":path", "/api/v1/orders"},
            {":scheme", "http"},
            {":authority", "localhost:8080"},
            {"content-type", "application/json"},
        }};

        streamId = engine.submitRequest(
            postHeaders.data(),
            postHeaders.size(),
            reinterpret_cast<const std::byte*>(transientPayload.data()),
            transientPayload.size());
        // Overwrite transient buffer before outbound frames are serialized.
        std::fill(transientPayload.begin(), transientPayload.end(), 'X');
    }

    ASSERT_EQ(streamId, 1);
    exchangeFrames();

    ASSERT_TRUE(server.receivedRequests.contains(1));
    EXPECT_EQ(server.receivedRequests.at(1).body, expectedPayload);

    ASSERT_TRUE(listener.streams.contains(1));
    EXPECT_TRUE(listener.streams.at(1).closed);
    EXPECT_EQ(listener.streams.at(1).findHeader(":status"), "201");
    EXPECT_EQ(listener.streams.at(1).body, expectedPayload);
}

TEST_F(NgHttp2EngineTest, SupportsHeaderListsLargerThanStackFastPath) {
    ASSERT_TRUE(engine.init(&listener));

    // Exceed kStackHeaderCapacity (32) to exercise the heapNvs fallback path.
    std::vector<std::pair<std::string, std::string>> dynamicStorage {};
    dynamicStorage.reserve(40);
    for (int i = 0; i < 36; ++i) {
        dynamicStorage.emplace_back("x-custom-hdr-" + std::to_string(i), "val-" + std::to_string(i));
    }

    std::vector<Http2HeaderField> headers {
        {":method", "GET"},
        {":path", "/many-headers"},
        {":scheme", "http"},
        {":authority", "localhost:8080"},
    };
    for (const auto& [k, v] : dynamicStorage) {
        headers.push_back(Http2HeaderField {k, v});
    }

    const std::int32_t streamId = engine.submitRequest(headers.data(), headers.size());
    ASSERT_EQ(streamId, 1);

    exchangeFrames();

    ASSERT_TRUE(server.receivedRequests.contains(1));
    EXPECT_EQ(server.receivedRequests.at(1).headers.size(), headers.size());
    EXPECT_TRUE(listener.streams.at(1).closed);
}

TEST_F(NgHttp2EngineTest, DemultiplexesConcurrentInFlightStreams) {
    ASSERT_TRUE(engine.init(&listener));
    server.nextResponse.status = "200";
    server.nextResponse.echoRequestBody = true;

    const std::array<Http2HeaderField, 4> postHeaders {{
        {":method", "POST"},
        {":path", "/echo"},
        {":scheme", "http"},
        {":authority", "localhost:8080"},
    }};

    const std::string body1 = "stream-one-payload";
    const std::string body3 = "stream-three-payload";

    const std::int32_t s1 = engine.submitRequest(
        postHeaders.data(), postHeaders.size(),
        reinterpret_cast<const std::byte*>(body1.data()), body1.size());
    const std::int32_t s3 = engine.submitRequest(
        postHeaders.data(), postHeaders.size(),
        reinterpret_cast<const std::byte*>(body3.data()), body3.size());

    ASSERT_EQ(s1, 1);
    ASSERT_EQ(s3, 3);

    exchangeFrames();

    ASSERT_TRUE(listener.streams.contains(1));
    ASSERT_TRUE(listener.streams.contains(3));
    EXPECT_EQ(listener.streams.at(1).body, body1);
    EXPECT_EQ(listener.streams.at(3).body, body3);
    EXPECT_TRUE(listener.streams.at(1).closed);
    EXPECT_TRUE(listener.streams.at(3).closed);
}

TEST_F(NgHttp2EngineTest, ReassemblesFramesWhenFedByteByByte) {
    ASSERT_TRUE(engine.init(&listener));
    server.nextResponse.status = "200";
    server.nextResponse.body = "fragmented-response-body";

    const auto headers = makeDefaultGetHeaders("/frag");
    ASSERT_EQ(engine.submitRequest(headers.data(), headers.size()), 1);

    pumpClientToServer();

    // Feed server's serialized HTTP/2 frames 1 byte at a time into feedData().
    const std::vector<std::byte> wireBytes = server.popToClient();
    ASSERT_FALSE(wireBytes.empty());
    for (const std::byte singleByte : wireBytes) {
        ASSERT_TRUE(engine.feedData(&singleByte, 1));
    }

    ASSERT_TRUE(listener.streams.contains(1));
    EXPECT_TRUE(listener.streams.at(1).closed);
    EXPECT_EQ(listener.streams.at(1).findHeader(":status"), "200");
    EXPECT_EQ(listener.streams.at(1).body, "fragmented-response-body");
}

TEST_F(NgHttp2EngineTest, ResetClearsSessionAndAllowsReinitialization) {
    ASSERT_TRUE(engine.init(&listener));
    const auto headers = makeDefaultGetHeaders();
    const std::string body = "in-flight-body";
    ASSERT_EQ(engine.submitRequest(
                  headers.data(), headers.size(),
                  reinterpret_cast<const std::byte*>(body.data()), body.size()),
              1);

    // Reset mid-flight before stream closes (must free active StreamBodyBuffer cleanly).
    engine.reset();
    EXPECT_FALSE(engine.isAlive());
    EXPECT_EQ(engine.listener(), nullptr);

    // Re-initializing starts stream IDs fresh at 1.
    ASSERT_TRUE(engine.init(&listener));
    EXPECT_TRUE(engine.isAlive());
    EXPECT_EQ(engine.submitRequest(headers.data(), headers.size()), 1);
}

TEST_F(NgHttp2EngineTest, WorksWithGoogleMockInterfaces) {
    ::testing::StrictMock<MockHttp2Engine> mockEngine;
    ::testing::NiceMock<MockHttp2EngineListener> mockListener;

    EXPECT_CALL(mockEngine, init(&mockListener)).WillOnce(::testing::Return(true));
    EXPECT_CALL(mockEngine, isAlive()).WillOnce(::testing::Return(true));

    EXPECT_TRUE(mockEngine.init(&mockListener));
    EXPECT_TRUE(mockEngine.isAlive());
}
