#ifndef HTTP2_CLIENT_NGHTTP2_ENGINE_TEST_HPP_
#define HTTP2_CLIENT_NGHTTP2_ENGINE_TEST_HPP_

#include "nghttp2/nghttp2Engine.hpp"

#include <gtest/gtest.h>
#include <nghttp2/nghttp2.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace http2::client {

/**
 * @file nghttp2EngineTest.hpp
 * @brief GoogleTest fixture and in-memory HTTP/2 peer helpers for testing NgHttp2Engine.
 */

/**
 * @struct RecordedStreamEvents
 * @brief Captures decoded headers, body bytes, and close status emitted for a single stream.
 */
struct RecordedStreamEvents {
    std::vector<std::pair<std::string, std::string>> headers {};
    std::string body {};
    bool closed {false};
    std::uint32_t errorCode {0xFFFFFFFFU};

    [[nodiscard]] std::string findHeader(std::string_view key) const {
        for (const auto& [k, v] : headers) {
            if (k == key) {
                return v;
            }
        }
        return {};
    }
};

/**
 * @class RecordingEngineListener
 * @brief Test double implementing @ref IHttp2EngineListener to record all engine events per stream.
 */
class RecordingEngineListener final : public IHttp2EngineListener {
public:
    void onHeader(std::int32_t streamId,
                  std::string_view name,
                  std::string_view value) noexcept override {
        streams[streamId].headers.emplace_back(std::string(name), std::string(value));
    }

    void onDataChunk(std::int32_t streamId,
                     const std::byte* data,
                     std::size_t size) noexcept override {
        streams[streamId].body.append(reinterpret_cast<const char*>(data), size);
    }

    void onStreamClose(std::int32_t streamId,
                       std::uint32_t errorCode) noexcept override {
        auto& entry = streams[streamId];
        entry.closed = true;
        entry.errorCode = errorCode;
    }

    std::unordered_map<std::int32_t, RecordedStreamEvents> streams {};
};

/**
 * @class InMemoryHttp2Server
 * @brief Lightweight in-memory nghttp2 server session used to verify wire-level framing of NgHttp2Engine.
 */
class InMemoryHttp2Server {
public:
    struct ReceivedRequest {
        std::vector<std::pair<std::string, std::string>> headers {};
        std::string body {};
        bool completed {false};
    };

    struct CannedResponse {
        std::string status {"200"};
        std::vector<std::pair<std::string, std::string>> extraHeaders {
            {"content-type", "application/json"}
        };
        std::string body {R"({"ok":true})"};
        bool echoRequestBody {false};
    };

    InMemoryHttp2Server() {
        nghttp2_session_callbacks* cbs = nullptr;
        nghttp2_session_callbacks_new(&cbs);
        nghttp2_session_callbacks_set_on_header_callback(cbs, &onHeader);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, &onDataChunk);
        nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, &onFrameRecv);
        nghttp2_session_server_new(&m_server, cbs, this);
        nghttp2_session_callbacks_del(cbs);

        nghttp2_submit_settings(m_server, NGHTTP2_FLAG_NONE, nullptr, 0);
    }

    ~InMemoryHttp2Server() {
        if (m_server) {
            nghttp2_session_del(m_server);
        }
    }

    InMemoryHttp2Server(const InMemoryHttp2Server&) = delete;
    InMemoryHttp2Server& operator=(const InMemoryHttp2Server&) = delete;

    [[nodiscard]] bool feedFromClient(const std::byte* data, std::size_t len) {
        const nghttp2_ssize rc = nghttp2_session_mem_recv2(
            m_server, reinterpret_cast<const uint8_t*>(data), len);
        return rc >= 0 && static_cast<std::size_t>(rc) == len;
    }

    [[nodiscard]] std::vector<std::byte> popToClient() {
        std::vector<std::byte> out {};
        const uint8_t* ptr = nullptr;
        while (const nghttp2_ssize n = nghttp2_session_mem_send2(m_server, &ptr)) {
            if (n <= 0) {
                break;
            }
            const auto* bytePtr = reinterpret_cast<const std::byte*>(ptr);
            out.insert(out.end(), bytePtr, bytePtr + n);
        }
        return out;
    }

    CannedResponse nextResponse {};
    std::unordered_map<std::int32_t, ReceivedRequest> receivedRequests {};

private:
    struct ReplyBuffer {
        std::string payload {};
        std::size_t offset {0};
    };

    std::unordered_map<std::int32_t, ReplyBuffer> m_replies {};
    nghttp2_session* m_server {nullptr};

    static int onHeader(nghttp2_session*,
                        const nghttp2_frame* frame,
                        const uint8_t* name,
                        size_t namelen,
                        const uint8_t* value,
                        size_t valuelen,
                        uint8_t,
                        void* userData) {
        if (frame->hd.type != NGHTTP2_HEADERS) {
            return 0;
        }
        auto* self = static_cast<InMemoryHttp2Server*>(userData);
        self->receivedRequests[frame->hd.stream_id].headers.emplace_back(
            std::string(reinterpret_cast<const char*>(name), namelen),
            std::string(reinterpret_cast<const char*>(value), valuelen));
        return 0;
    }

    static int onDataChunk(nghttp2_session*,
                           uint8_t,
                           int32_t streamId,
                           const uint8_t* data,
                           size_t len,
                           void* userData) {
        auto* self = static_cast<InMemoryHttp2Server*>(userData);
        self->receivedRequests[streamId].body.append(reinterpret_cast<const char*>(data), len);
        return 0;
    }

    static nghttp2_ssize onReadReply(nghttp2_session*,
                                     int32_t,
                                     uint8_t* buf,
                                     size_t length,
                                     uint32_t* dataFlags,
                                     nghttp2_data_source* source,
                                     void*) {
        auto* reply = static_cast<ReplyBuffer*>(source->ptr);
        const std::size_t rem = reply->payload.size() - reply->offset;
        const std::size_t toCopy = std::min(length, rem);
        if (toCopy > 0) {
            std::memcpy(buf, reply->payload.data() + reply->offset, toCopy);
            reply->offset += toCopy;
        }
        if (reply->offset >= reply->payload.size()) {
            *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
        }
        return static_cast<nghttp2_ssize>(toCopy);
    }

    static int onFrameRecv(nghttp2_session* session,
                           const nghttp2_frame* frame,
                           void* userData) {
        auto* self = static_cast<InMemoryHttp2Server*>(userData);
        if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA) &&
            (frame->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
            const std::int32_t sid = frame->hd.stream_id;
            self->receivedRequests[sid].completed = true;

            std::vector<nghttp2_nv> nvs {};
            nvs.push_back(nghttp2_nv {
                const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(":status")),
                const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(self->nextResponse.status.data())),
                7,
                self->nextResponse.status.size(),
                NGHTTP2_NV_FLAG_NONE
            });

            for (const auto& [k, v] : self->nextResponse.extraHeaders) {
                nvs.push_back(nghttp2_nv {
                    const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(k.data())),
                    const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(v.data())),
                    k.size(),
                    v.size(),
                    NGHTTP2_NV_FLAG_NONE
                });
            }

            ReplyBuffer& reply = self->m_replies[sid];
            reply.payload = self->nextResponse.echoRequestBody
                                ? self->receivedRequests[sid].body
                                : self->nextResponse.body;
            reply.offset = 0;

            nghttp2_data_provider2 prd {};
            prd.source.ptr = &reply;
            prd.read_callback = &onReadReply;

            nghttp2_submit_response2(session, sid, nvs.data(), nvs.size(), &prd);
        }
        return 0;
    }
};

/**
 * @class NgHttp2EngineTest
 * @brief GoogleTest fixture providing an initialized @ref NgHttp2Engine and in-memory HTTP/2 peer.
 */
class NgHttp2EngineTest : public ::testing::Test {
protected:
    void pumpClientToServer() {
        const std::byte* out = nullptr;
        while (const std::size_t len = engine.popOutboundData(out)) {
            ASSERT_NE(out, nullptr);
            ASSERT_TRUE(server.feedFromClient(out, len));
        }
    }

    void pumpServerToClient() {
        const std::vector<std::byte> srvBytes = server.popToClient();
        if (!srvBytes.empty()) {
            ASSERT_TRUE(engine.feedData(srvBytes.data(), srvBytes.size()));
        }
    }

    void exchangeFrames(int rounds = 4) {
        for (int i = 0; i < rounds; ++i) {
            pumpClientToServer();
            pumpServerToClient();
        }
    }

    RecordingEngineListener listener {};
    NgHttp2Engine engine {};
    InMemoryHttp2Server server {};
};

} // namespace http2::client

#endif // HTTP2_CLIENT_NGHTTP2_ENGINE_TEST_HPP_
