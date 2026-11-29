/**
 * @file Http2ModelsTest.cpp
 * @brief Unit tests for Http2ClientConfig, Http2Request, and Http2Response.
 */

#include "Http2ClientConfig.hpp"
#include "Http2Request.hpp"
#include "Http2Response.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>

TEST(Http2ClientConfigTest, ValidatesEndpointAndPowerOfTwoRingSize) {
    Http2ClientConfig cfg {};
    EXPECT_EQ(cfg.defaultScheme, "http");
    EXPECT_EQ(cfg.rxRingBufferBytes, 1U << 20U);
    EXPECT_FALSE(cfg.isValid());

    cfg.tcpConfig.host = "127.0.0.1";
    cfg.tcpConfig.port = 8080;
    EXPECT_TRUE(cfg.isValid());

    // Below minimum (4096) must be rejected.
    cfg.rxRingBufferBytes = 2048U;
    EXPECT_FALSE(cfg.isValid());

    // Non-power-of-two must be rejected.
    cfg.rxRingBufferBytes = 5000U;
    EXPECT_FALSE(cfg.isValid());

    // Exact minimum power-of-two must succeed.
    cfg.rxRingBufferBytes = 4096U;
    EXPECT_TRUE(cfg.isValid());
}

TEST(Http2RequestTest, InlineHeadersCapacityAndSetBody) {
    Http2Request req {};
    EXPECT_EQ(req.method, "GET");
    EXPECT_EQ(req.path, "/");
    EXPECT_EQ(req.headerCount, 0U);
    EXPECT_EQ(req.body, nullptr);
    EXPECT_EQ(req.bodySize, 0U);

    for (std::size_t i = 0; i < Http2Request::kMaxCustomHeaders; ++i) {
        EXPECT_TRUE(req.addHeader("x-hdr", "value"));
    }
    EXPECT_EQ(req.headerCount, Http2Request::kMaxCustomHeaders);

    // Adding beyond kMaxCustomHeaders returns false without overflowing.
    EXPECT_FALSE(req.addHeader("x-overflow", "1"));
    EXPECT_EQ(req.headerCount, Http2Request::kMaxCustomHeaders);

    constexpr std::string_view kPayload = R"({"ueId":"imsi-001010000000001"})";
    req.setBody(kPayload);
    ASSERT_NE(req.body, nullptr);
    EXPECT_EQ(req.bodySize, kPayload.size());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(req.body), req.bodySize), kPayload);
}

TEST(Http2ResponseTest, HeaderArenaBodyAccumulationAndReset) {
    Http2Response resp {};
    resp.reserve(1024, 2048);
    resp.reset(3);

    EXPECT_EQ(resp.streamId, 3);
    EXPECT_EQ(resp.statusCode, 0);
    EXPECT_EQ(resp.errorCode, 0U);
    EXPECT_EQ(resp.headerCount(), 0U);
    EXPECT_EQ(resp.bodySize(), 0U);

    EXPECT_TRUE(resp.appendHeader("content-type", "application/problem+json"));
    EXPECT_TRUE(resp.appendHeader("3gpp-sbi-message-priority", "10"));
    ASSERT_EQ(resp.headerCount(), 2U);

    EXPECT_EQ(resp.headerAt(0).name, "content-type");
    EXPECT_EQ(resp.headerAt(0).value, "application/problem+json");
    EXPECT_EQ(resp.headerAt(1).name, "3gpp-sbi-message-priority");
    EXPECT_EQ(resp.headerAt(1).value, "10");

    // Out-of-bounds headerAt (>= headerCount()) returns empty views safely.
    EXPECT_TRUE(resp.headerAt(2).name.empty());
    EXPECT_TRUE(resp.headerAt(2).value.empty());

    EXPECT_EQ(resp.findHeader("content-type"), "application/problem+json");
    EXPECT_TRUE(resp.findHeader("non-existent").empty());

    // Append body across multiple chunks plus null/zero-size no-op.
    const std::string chunk1 = R"({"status":404,)";
    const std::string chunk2 = R"("cause":"CONTEXT_NOT_FOUND"})";
    EXPECT_TRUE(resp.appendBody(nullptr, 0));
    EXPECT_TRUE(resp.appendBody(reinterpret_cast<const std::byte*>(chunk1.data()), chunk1.size()));
    EXPECT_TRUE(resp.appendBody(reinterpret_cast<const std::byte*>(chunk2.data()), chunk2.size()));
    EXPECT_EQ(resp.bodyAsStringView(), R"({"status":404,"cause":"CONTEXT_NOT_FOUND"})");

    // Fill up to kMaxHeaders and verify overflow guard.
    while (resp.headerCount() < Http2Response::kMaxHeaders) {
        EXPECT_TRUE(resp.appendHeader("k", "v"));
    }
    EXPECT_FALSE(resp.appendHeader("extra", "val"));

    // Reset clears contents for next stream reuse.
    resp.statusCode = 404;
    resp.errorCode = 2U;
    resp.reset(7);
    EXPECT_EQ(resp.streamId, 7);
    EXPECT_EQ(resp.statusCode, 0);
    EXPECT_EQ(resp.errorCode, 0U);
    EXPECT_EQ(resp.headerCount(), 0U);
    EXPECT_EQ(resp.bodySize(), 0U);
}
