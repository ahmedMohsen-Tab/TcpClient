/**
 * @file Http2ClientTest.cpp
 * @brief End-to-end unit tests for Http2Client over ephemeral loopback TCP sockets.
 */

#include "Http2Client.hpp"
#include "mocks/MockHttp2Client.hpp"

#include <gtest/gtest.h>
#include <nghttp2/nghttp2.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unordered_map>
#include <unistd.h>
#include <vector>

using namespace http2::client;

namespace {

/**
 * @brief Lightweight loopback HTTP/2 (h2c) server running on an OS-assigned ephemeral port.
 */
class LoopbackH2Server {
public:
    LoopbackH2Server() {
        m_listenFd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (m_listenFd < 0) {
            return;
        }
        int opt = 1;
        ::setsockopt(m_listenFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(0);

        if (::bind(m_listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(m_listenFd, 4) != 0) {
            ::close(m_listenFd);
            m_listenFd = -1;
            return;
        }

        socklen_t len = sizeof(addr);
        if (::getsockname(m_listenFd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            m_port = ntohs(addr.sin_port);
        }

        m_running.store(true, std::memory_order_release);
        m_thread = std::thread([this]() { serveOneConnection(); });
    }

    ~LoopbackH2Server() {
        stop();
    }

    void stop() {
        if (m_running.exchange(false, std::memory_order_acq_rel)) {
            if (m_listenFd >= 0) {
                ::shutdown(m_listenFd, SHUT_RDWR);
                ::close(m_listenFd);
                m_listenFd = -1;
            }
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

    [[nodiscard]] std::uint16_t port() const noexcept {
        return m_port;
    }

private:
    struct StreamState {
        std::string method {};
        std::string path {};
        std::string authority {};
        std::string reqBody {};
        std::string respBody {};
        std::size_t offset {0};
    };

    std::unordered_map<std::int32_t, StreamState> m_streams {};
    std::int32_t m_heldStream {-1}; ///< A "/hold" request, answered when "/release" arrives.
    int m_listenFd {-1};
    std::uint16_t m_port {0};
    std::atomic<bool> m_running {false};
    std::thread m_thread {};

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
        auto* self = static_cast<LoopbackH2Server*>(userData);
        auto& st = self->m_streams[frame->hd.stream_id];
        const std::string_view k(reinterpret_cast<const char*>(name), namelen);
        const std::string_view v(reinterpret_cast<const char*>(value), valuelen);
        if (k == ":method") {
            st.method = std::string(v);
        } else if (k == ":path") {
            st.path = std::string(v);
        } else if (k == ":authority") {
            st.authority = std::string(v);
        }
        return 0;
    }

    static int onDataChunk(nghttp2_session*,
                           uint8_t,
                           int32_t streamId,
                           const uint8_t* data,
                           size_t len,
                           void* userData) {
        auto* self = static_cast<LoopbackH2Server*>(userData);
        self->m_streams[streamId].reqBody.append(reinterpret_cast<const char*>(data), len);
        return 0;
    }

    static nghttp2_ssize onReadReply(nghttp2_session*,
                                     int32_t,
                                     uint8_t* buf,
                                     size_t length,
                                     uint32_t* dataFlags,
                                     nghttp2_data_source* source,
                                     void*) {
        auto* st = static_cast<StreamState*>(source->ptr);
        const std::size_t rem = st->respBody.size() - st->offset;
        const std::size_t toCopy = std::min(length, rem);
        if (toCopy > 0) {
            std::memcpy(buf, st->respBody.data() + st->offset, toCopy);
            st->offset += toCopy;
        }
        if (st->offset >= st->respBody.size()) {
            *dataFlags |= NGHTTP2_DATA_FLAG_EOF;
        }
        return static_cast<nghttp2_ssize>(toCopy);
    }

    static int onFrameRecv(nghttp2_session* session,
                           const nghttp2_frame* frame,
                           void* userData) {
        if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA) &&
            (frame->hd.flags & NGHTTP2_FLAG_END_STREAM)) {
            auto* self = static_cast<LoopbackH2Server*>(userData);
            const std::int32_t sid = frame->hd.stream_id;
            StreamState& st = self->m_streams[sid];
            st.respBody = st.method + " " + st.path + " [" + st.authority + "] " + st.reqBody;
            st.offset = 0;

            const nghttp2_nv hdrs[] = {
                {const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(":status")),
                 const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>("200")),
                 7, 3, NGHTTP2_NV_FLAG_NONE},
                {const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>("content-type")),
                 const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>("text/plain")),
                 12, 10, NGHTTP2_NV_FLAG_NONE},
            };

            if (st.path == "/hold") {
                self->m_heldStream = sid;
                return 0;
            }

            nghttp2_data_provider2 prd {};
            prd.source.ptr = &st;
            prd.read_callback = &onReadReply;
            nghttp2_submit_response2(session, sid, hdrs, 2, &prd);

            if (st.path == "/release" && self->m_heldStream > 0) {
                nghttp2_data_provider2 heldPrd {};
                heldPrd.source.ptr = &self->m_streams[self->m_heldStream];
                heldPrd.read_callback = &onReadReply;
                nghttp2_submit_response2(session, self->m_heldStream, hdrs, 2, &heldPrd);
                self->m_heldStream = -1;
            }
        }
        return 0;
    }

    void serveOneConnection() {
        const int cfd = ::accept(m_listenFd, nullptr, nullptr);
        if (cfd < 0) {
            return;
        }

        nghttp2_session_callbacks* cbs = nullptr;
        nghttp2_session_callbacks_new(&cbs);
        nghttp2_session_callbacks_set_on_header_callback(cbs, &onHeader);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs, &onDataChunk);
        nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, &onFrameRecv);

        nghttp2_session* srv = nullptr;
        nghttp2_session_server_new(&srv, cbs, this);
        nghttp2_session_callbacks_del(cbs);

        nghttp2_submit_settings(srv, NGHTTP2_FLAG_NONE, nullptr, 0);

        auto flushOut = [&]() -> bool {
            const uint8_t* out = nullptr;
            while (const nghttp2_ssize n = nghttp2_session_mem_send2(srv, &out)) {
                if (n < 0) {
                    return false;
                }
                if (::send(cfd, out, static_cast<std::size_t>(n), MSG_NOSIGNAL) <= 0) {
                    return false;
                }
            }
            return true;
        };

        (void)flushOut();

        uint8_t buf[4096];
        while (m_running.load(std::memory_order_relaxed)) {
            const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) {
                break;
            }
            if (nghttp2_session_mem_recv2(srv, buf, static_cast<std::size_t>(n)) < 0) {
                break;
            }
            if (!flushOut()) {
                break;
            }
        }

        nghttp2_session_del(srv);
        ::close(cfd);
    }
};

struct ClientTestCapture {
    std::atomic<int> count {0};
    std::unordered_map<std::int32_t, int> statusByStream {};
    std::unordered_map<std::int32_t, std::string> bodyByStream {};

    static void onResponse(void* ctx, const Http2Response& resp) noexcept {
        auto* self = static_cast<ClientTestCapture*>(ctx);
        self->statusByStream[resp.streamId] = resp.statusCode;
        self->bodyByStream[resp.streamId] = std::string(resp.bodyAsStringView());
        self->count.fetch_add(1, std::memory_order_release);
    }
};

} // namespace

TEST(Http2ClientTest, UnconnectedClientRejectsOperationsCleanly) {
    Http2ClientConfig badCfg {};
    Http2Client concreteClient(badCfg);
    IHttp2Client& client = concreteClient;

    EXPECT_FALSE(client.isConnected());
    EXPECT_EQ(client.activeStreams(), 0U);
    EXPECT_FALSE(client.connect());

    Http2Request req {};
    EXPECT_EQ(client.sendRequest(req, nullptr, nullptr), -1);
    EXPECT_TRUE(client.close());

    ::testing::StrictMock<MockHttp2Client> mockClient;
    EXPECT_CALL(mockClient, isConnected()).WillOnce(::testing::Return(false));
    EXPECT_FALSE(mockClient.isConnected());
}

TEST(Http2ClientTest, EndToEndMultiplexedGetAndPostOverLoopback) {
    LoopbackH2Server server;
    ASSERT_NE(server.port(), 0);

    Http2ClientConfig cfg {};
    cfg.tcpConfig.host = "127.0.0.1";
    cfg.tcpConfig.port = server.port();

    Http2Client client(cfg);
    ASSERT_TRUE(client.connect());
    EXPECT_TRUE(client.isConnected());

    // Stream 1: GET request using auto-resolved default authority ("127.0.0.1:<port>")
    Http2Request getReq {};
    getReq.method = "GET";
    getReq.path = "/nnrf-nfm/v1/nf-instances";
    (void)getReq.addHeader("accept", "application/json");

    // Stream 3: POST request with SBI JSON payload
    Http2Request postReq {};
    postReq.method = "POST";
    postReq.path = "/nsmf-pdusession/v1/sm-contexts";
    (void)postReq.addHeader("content-type", "application/json");
    postReq.setBody(R"({"dnn":"internet"})");

    // Validation guard: empty method must fail with -1 without breaking connection.
    Http2Request invalidReq {};
    invalidReq.method = "";
    EXPECT_EQ(client.sendRequest(invalidReq, nullptr, nullptr), -1);

    ClientTestCapture capture {};
    const std::int32_t s1 = client.sendRequest(getReq, &ClientTestCapture::onResponse, &capture);
    const std::int32_t s3 = client.sendRequest(postReq, &ClientTestCapture::onResponse, &capture);
    ASSERT_EQ(s1, 1);
    ASSERT_EQ(s3, 3);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (capture.count.load(std::memory_order_acquire) < 2 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    ASSERT_EQ(capture.count.load(std::memory_order_acquire), 2);
    EXPECT_EQ(client.activeStreams(), 0U);
    EXPECT_EQ(capture.statusByStream[1], 200);
    EXPECT_EQ(capture.statusByStream[3], 200);

    const std::string expectedAuth = "127.0.0.1:" + std::to_string(server.port());
    EXPECT_EQ(capture.bodyByStream[1], "GET /nnrf-nfm/v1/nf-instances [" + expectedAuth + "] ");
    EXPECT_EQ(capture.bodyByStream[3],
              "POST /nsmf-pdusession/v1/sm-contexts [" + expectedAuth + R"(] {"dnn":"internet"})");

    EXPECT_TRUE(client.close());
    EXPECT_FALSE(client.isConnected());
    server.stop();
}

// The app thread sends while the RX thread receives earlier responses: the normal way to use the
// client. Before the engine mutex this crashed or corrupted the connection within ~40 requests.
TEST(Http2ClientTest, ConcurrentSendAndReceiveDeliversEveryResponse) {
    LoopbackH2Server server;
    ASSERT_NE(server.port(), 0);

    Http2ClientConfig cfg {};
    cfg.tcpConfig.host = "127.0.0.1";
    cfg.tcpConfig.port = server.port();
    Http2Client client(cfg);
    ASSERT_TRUE(client.connect());

    struct Counter {
        std::atomic<int> ok {0};
        std::atomic<int> done {0};
        static void onResponse(void* ctx, const Http2Response& resp) noexcept {
            auto* self = static_cast<Counter*>(ctx);
            if (resp.statusCode == 200 && resp.errorCode == 0) {
                self->ok.fetch_add(1, std::memory_order_relaxed);
            }
            self->done.fetch_add(1, std::memory_order_release);
        }
    } counter {};

    Http2Request req {};
    req.method = "GET";
    req.path = "/health";

    constexpr int kTotal = 2000;
    constexpr int kWindow = 50; // In flight at once, well under the 256 stream slots
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    int sent = 0;
    while (sent < kTotal && std::chrono::steady_clock::now() < deadline) {
        if (sent - counter.done.load(std::memory_order_acquire) >= kWindow) {
            std::this_thread::yield();
            continue;
        }
        ASSERT_GT(client.sendRequest(req, &Counter::onResponse, &counter), 0) << "request " << sent;
        ++sent;
    }
    while (counter.done.load(std::memory_order_acquire) < kTotal &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(sent, kTotal);
    EXPECT_EQ(counter.ok.load(), kTotal);
    EXPECT_TRUE(client.isConnected());
    EXPECT_TRUE(client.close());
    server.stop();
}

// A ResponseCallback may send a follow-up request (e.g. an AMF chaining NF calls).
TEST(Http2ClientTest, ResponseCallbackCanSendFollowUpRequest) {
    LoopbackH2Server server;
    ASSERT_NE(server.port(), 0);

    Http2ClientConfig cfg {};
    cfg.tcpConfig.host = "127.0.0.1";
    cfg.tcpConfig.port = server.port();
    Http2Client client(cfg);
    ASSERT_TRUE(client.connect());

    struct Chain {
        Http2Client* client {nullptr};
        Http2Request followUp {};
        std::atomic<std::int32_t> followUpStream {0};
        ClientTestCapture capture {};
        static void onFirst(void* ctx, const Http2Response& resp) noexcept {
            auto* self = static_cast<Chain*>(ctx);
            ClientTestCapture::onResponse(&self->capture, resp);
            self->followUpStream.store(
                self->client->sendRequest(self->followUp, &ClientTestCapture::onResponse, &self->capture),
                std::memory_order_release);
        }
    } chain {};
    chain.client = &client;
    chain.followUp.method = "GET";
    chain.followUp.path = "/second";

    Http2Request first {};
    first.method = "GET";
    first.path = "/first";
    ASSERT_EQ(client.sendRequest(first, &Chain::onFirst, &chain), 1);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (chain.capture.count.load(std::memory_order_acquire) < 2 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(chain.followUpStream.load(std::memory_order_acquire), 3);
    ASSERT_EQ(chain.capture.count.load(std::memory_order_acquire), 2);
    EXPECT_EQ(chain.capture.statusByStream[3], 200);
    EXPECT_TRUE(client.close());
    server.stop();
}

// close() inside a ResponseCallback must not free the engine or transport under nghttp2's feet.
TEST(Http2ClientTest, CloseFromResponseCallbackOnlyStopsTheSession) {
    LoopbackH2Server server;
    ASSERT_NE(server.port(), 0);

    Http2ClientConfig cfg {};
    cfg.tcpConfig.host = "127.0.0.1";
    cfg.tcpConfig.port = server.port();
    Http2Client client(cfg);
    ASSERT_TRUE(client.connect());

    struct Closer {
        Http2Client* client {nullptr};
        std::atomic<int> closeResult {-1};
        static void onResponse(void* ctx, const Http2Response&) noexcept {
            auto* self = static_cast<Closer*>(ctx);
            self->closeResult.store(self->client->close() ? 1 : 0, std::memory_order_release);
        }
    } closer {};
    closer.client = &client;

    Http2Request req {};
    req.method = "GET";
    req.path = "/close-me";
    ASSERT_EQ(client.sendRequest(req, &Closer::onResponse, &closer), 1);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (closer.closeResult.load(std::memory_order_acquire) < 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(closer.closeResult.load(std::memory_order_acquire), 0); // Deferred, not torn down
    EXPECT_FALSE(client.isConnected());
    EXPECT_EQ(client.sendRequest(req, nullptr, nullptr), -1);
    EXPECT_TRUE(client.close()); // The owner's close() frees everything
    server.stop();
}

// Regression test: stream 1 stays open while 255 requests complete, so request 257 gets stream 513,
// whose home slot is stream 1's. Before the fix sendRequest() returned -1 but still sent the request.
TEST(Http2ClientTest, RequestSharingASlotWithALongLivedStreamSucceeds) {
    LoopbackH2Server server;
    ASSERT_NE(server.port(), 0);

    Http2ClientConfig cfg {};
    cfg.tcpConfig.host = "127.0.0.1";
    cfg.tcpConfig.port = server.port();
    Http2Client client(cfg);
    ASSERT_TRUE(client.connect());

    ClientTestCapture capture {};
    Http2Request hold {};
    hold.method = "GET";
    hold.path = "/hold";
    ASSERT_EQ(client.sendRequest(hold, &ClientTestCapture::onResponse, &capture), 1);

    Http2Request fast {};
    fast.method = "GET";
    fast.path = "/fast";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (int i = 1; i <= 255; ++i) {
        ASSERT_GT(client.sendRequest(fast, &ClientTestCapture::onResponse, &capture), 0);
        while (capture.count.load(std::memory_order_acquire) < i &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        ASSERT_EQ(capture.count.load(std::memory_order_acquire), i);
    }

    Http2Request post {};
    post.method = "POST";
    post.path = "/release";
    post.setBody(R"({"dnn":"internet"})");
    ASSERT_EQ(client.sendRequest(post, &ClientTestCapture::onResponse, &capture), 513);

    while (capture.count.load(std::memory_order_acquire) < 257 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(capture.count.load(std::memory_order_acquire), 257);
    EXPECT_EQ(capture.statusByStream[513], 200);
    EXPECT_EQ(capture.statusByStream[1], 200);
    EXPECT_EQ(client.activeStreams(), 0U);
    EXPECT_TRUE(client.close());
    server.stop();
}
