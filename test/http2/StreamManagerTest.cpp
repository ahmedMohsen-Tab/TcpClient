/**
 * @file StreamManagerTest.cpp
 * @brief Unit tests for O(1) StreamManager routing, status parsing, slot collisions, and lifecycle.
 */

#include "StreamManager.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

using namespace http2::client;

namespace {

struct CallbackRecord {
    int callCount {0};
    std::int32_t streamId {-1};
    int statusCode {0};
    std::uint32_t errorCode {0};
    std::string contentType {};
    std::string body {};

    static void capture(void* ctx, const Http2Response& resp) noexcept {
        auto* rec = static_cast<CallbackRecord*>(ctx);
        ++rec->callCount;
        rec->streamId = resp.streamId;
        rec->statusCode = resp.statusCode;
        rec->errorCode = resp.errorCode;
        rec->contentType = std::string(resp.findHeader("content-type"));
        rec->body = std::string(resp.bodyAsStringView());
    }
};

} // namespace

TEST(StreamManagerTest, RejectsInvalidAndDuplicateStreamIdsButNotSlotCollisions) {
    StreamManager mgr {};
    ASSERT_TRUE(mgr.init());
    EXPECT_EQ(mgr.activeStreamCount(), 0U);

    EXPECT_FALSE(mgr.registerStream(0, &CallbackRecord::capture, nullptr));
    EXPECT_FALSE(mgr.registerStream(-3, &CallbackRecord::capture, nullptr));

    EXPECT_TRUE(mgr.registerStream(1, &CallbackRecord::capture, nullptr));
    EXPECT_EQ(mgr.activeStreamCount(), 1U);

    // A duplicate stream ID fails; a stream sharing stream 1's home slot (1 + 2*kMaxSlots) does not.
    EXPECT_FALSE(mgr.registerStream(1, &CallbackRecord::capture, nullptr));
    const auto collidingStreamId = static_cast<std::int32_t>(1 + (2 * StreamManager::kMaxSlots));
    EXPECT_TRUE(mgr.registerStream(collidingStreamId, &CallbackRecord::capture, nullptr));
    EXPECT_EQ(mgr.activeStreamCount(), 2U);
}

// Regression test: streams 1, 513 and 1025 share home slot 0. Before the fix, 513 could not be
// registered while stream 1 was open, although its request was already queued for sending.
TEST(StreamManagerTest, StreamsSharingAHomeSlotAreAllRouted) {
    StreamManager mgr {};
    ASSERT_TRUE(mgr.init());
    CallbackRecord rec1 {};
    CallbackRecord rec513 {};
    CallbackRecord rec1025 {};

    ASSERT_TRUE(mgr.registerStream(1, &CallbackRecord::capture, &rec1));
    ASSERT_TRUE(mgr.registerStream(513, &CallbackRecord::capture, &rec513));
    ASSERT_TRUE(mgr.registerStream(1025, &CallbackRecord::capture, &rec1025));

    // Close the middle stream of the chain first: 1025 must still be found behind the empty slot.
    mgr.onHeader(513, ":status", "201");
    mgr.onStreamClose(513, 0U);
    mgr.onHeader(1025, ":status", "202");
    mgr.onStreamClose(1025, 0U);
    mgr.onHeader(1, ":status", "200");
    mgr.onStreamClose(1, 0U);

    EXPECT_EQ(rec513.callCount, 1);
    EXPECT_EQ(rec513.statusCode, 201);
    EXPECT_EQ(rec1025.callCount, 1);
    EXPECT_EQ(rec1025.statusCode, 202);
    EXPECT_EQ(rec1.callCount, 1);
    EXPECT_EQ(rec1.statusCode, 200);
    EXPECT_EQ(mgr.activeStreamCount(), 0U);
}

TEST(StreamManagerTest, FullTableRejectsRegistrationUntilASlotFrees) {
    StreamManager mgr {};
    ASSERT_TRUE(mgr.init());

    // Worst case: kMaxSlots streams that all share one home slot (IDs 512 apart).
    constexpr auto kStride = static_cast<std::int32_t>(2 * StreamManager::kMaxSlots);
    std::vector<std::int32_t> ids {};
    for (std::size_t i = 0; i < StreamManager::kMaxSlots; ++i) {
        ids.push_back(1 + kStride * static_cast<std::int32_t>(i));
        ASSERT_TRUE(mgr.registerStream(ids.back(), nullptr, nullptr));
    }
    EXPECT_EQ(mgr.activeStreamCount(), StreamManager::kMaxSlots);
    EXPECT_FALSE(mgr.registerStream(3, nullptr, nullptr));

    CallbackRecord rec {};
    mgr.onStreamClose(ids[100], 0U);
    EXPECT_TRUE(mgr.registerStream(3, &CallbackRecord::capture, &rec));
    mgr.onStreamClose(3, 0U);
    EXPECT_EQ(rec.callCount, 1);
}

TEST(StreamManagerTest, RoutesOutOfOrderMultiplexedStreamsAndReusesSlotAfterClose) {
    StreamManager mgr {};
    ASSERT_TRUE(mgr.init());

    CallbackRecord rec1 {};
    CallbackRecord rec3 {};

    ASSERT_TRUE(mgr.registerStream(1, &CallbackRecord::capture, &rec1));
    ASSERT_TRUE(mgr.registerStream(3, &CallbackRecord::capture, &rec3));
    EXPECT_EQ(mgr.activeStreamCount(), 2U);

    // Events for unregistered stream 99 are safely ignored.
    mgr.onHeader(99, ":status", "500");
    mgr.onStreamClose(99, 0);
    EXPECT_EQ(mgr.activeStreamCount(), 2U);

    // Interleave headers and body chunks across Stream 3 and Stream 1; finish Stream 3 first.
    mgr.onHeader(3, ":status", "201");
    mgr.onHeader(1, ":status", "200");
    mgr.onHeader(3, "content-type", "application/json");
    mgr.onHeader(1, "content-type", "text/plain");

    const std::string body3 = R"({"created":true})";
    const std::string body1PartA = "hello ";
    const std::string body1PartB = "5g-sbi";

    mgr.onDataChunk(3, reinterpret_cast<const std::byte*>(body3.data()), body3.size());
    mgr.onDataChunk(1, reinterpret_cast<const std::byte*>(body1PartA.data()), body1PartA.size());

    mgr.onStreamClose(3, 0U);
    EXPECT_EQ(mgr.activeStreamCount(), 1U);
    EXPECT_EQ(rec3.callCount, 1);
    EXPECT_EQ(rec3.streamId, 3);
    EXPECT_EQ(rec3.statusCode, 201);
    EXPECT_EQ(rec3.contentType, "application/json");
    EXPECT_EQ(rec3.body, body3);
    EXPECT_EQ(rec1.callCount, 0);

    mgr.onDataChunk(1, reinterpret_cast<const std::byte*>(body1PartB.data()), body1PartB.size());
    mgr.onStreamClose(1, 0U);
    EXPECT_EQ(mgr.activeStreamCount(), 0U);
    EXPECT_EQ(rec1.callCount, 1);
    EXPECT_EQ(rec1.streamId, 1);
    EXPECT_EQ(rec1.statusCode, 200);
    EXPECT_EQ(rec1.contentType, "text/plain");
    EXPECT_EQ(rec1.body, "hello 5g-sbi");

    // Once Stream 1 is closed, its slot is immediately reusable for wrap-around stream IDs.
    const auto wrapStreamId = static_cast<std::int32_t>(1 + (2 * StreamManager::kMaxSlots));
    EXPECT_TRUE(mgr.registerStream(wrapStreamId, &CallbackRecord::capture, &rec1));
}

TEST(StreamManagerTest, ParsesNonStandardAndMalformedStatusCodesGracefully) {
    StreamManager mgr {};
    ASSERT_TRUE(mgr.init());

    CallbackRecord rec {};
    ASSERT_TRUE(mgr.registerStream(1, &CallbackRecord::capture, &rec));
    mgr.onHeader(1, ":status", "invalid");
    mgr.onStreamClose(1, 7U);
    EXPECT_EQ(rec.statusCode, 0);
    EXPECT_EQ(rec.errorCode, 7U);

    ASSERT_TRUE(mgr.registerStream(3, &CallbackRecord::capture, &rec));
    mgr.onHeader(3, ":status", "99");
    mgr.onStreamClose(3, 0U);
    EXPECT_EQ(rec.statusCode, 99);

    ASSERT_TRUE(mgr.registerStream(5, nullptr, nullptr));
    mgr.clear();
    EXPECT_EQ(mgr.activeStreamCount(), 0U);
}
