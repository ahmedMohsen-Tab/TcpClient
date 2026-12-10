/**
 * @file TcpClientTest.cpp
 * @brief Unit tests for TcpClientConfig and TcpClient over ephemeral loopback sockets.
 */

#include "tcpConnection/TcpClientConfig.hpp"
#include "tcpConnection/tcpClient.hpp"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>

using namespace http2::client;

namespace {

/**
 * @brief Helper creating an IPv4 loopback listening socket bound to an OS-assigned ephemeral port.
 */
class EphemeralTcpListener {
public:
    EphemeralTcpListener() {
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

        if (::bind(m_listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(m_listenFd);
            m_listenFd = -1;
            return;
        }
        if (::listen(m_listenFd, 4) != 0) {
            ::close(m_listenFd);
            m_listenFd = -1;
            return;
        }

        socklen_t len = sizeof(addr);
        if (::getsockname(m_listenFd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
            m_port = ntohs(addr.sin_port);
        }
    }

    ~EphemeralTcpListener() {
        if (m_listenFd >= 0) {
            ::close(m_listenFd);
        }
    }

    [[nodiscard]] int acceptClient() const {
        return ::accept(m_listenFd, nullptr, nullptr);
    }

    [[nodiscard]] std::uint16_t port() const noexcept {
        return m_port;
    }

private:
    int m_listenFd {-1};
    std::uint16_t m_port {0};
};

std::atomic<std::size_t> g_statelessBytesReceived {0};

void statelessRxCallback(const std::byte* /*data*/, std::size_t size) noexcept {
    g_statelessBytesReceived.fetch_add(size, std::memory_order_relaxed);
}

struct RxCapture {
    std::mutex mtx {};
    std::string received {};
    std::atomic<TcpClient*> clientToClose {nullptr}; // Set by the test thread, read by the RX thread.
    std::atomic<bool> closedInsideCallback {false};

    static void onData(void* ctx, const std::byte* data, std::size_t size) noexcept {
        auto* self = static_cast<RxCapture*>(ctx);
        {
            std::lock_guard<std::mutex> lock(self->mtx);
            self->received.append(reinterpret_cast<const char*>(data), size);
        }
        if (TcpClient* client = self->clientToClose.load(std::memory_order_acquire)) {
            (void)client->close();
            self->closedInsideCallback.store(true, std::memory_order_release);
        }
    }

    [[nodiscard]] std::size_t size() {
        std::lock_guard<std::mutex> lock(mtx);
        return received.size();
    }

    [[nodiscard]] std::string str() {
        std::lock_guard<std::mutex> lock(mtx);
        return received;
    }
};

} // namespace

TEST(TcpClientConfigTest, DefaultsAndValidation) {
    TcpClientConfig cfg {};
    EXPECT_EQ(cfg.port, 0);
    EXPECT_EQ(cfg.busyPollMicroseconds, 50);
    EXPECT_EQ(cfg.recvBufferBytes, 1 << 20);
    EXPECT_EQ(cfg.sendBufferBytes, 1 << 20);
    EXPECT_FALSE(cfg.spinPollRx);
    EXPECT_TRUE(cfg.enableQuickAck);
    EXPECT_FALSE(cfg.isValid());

    cfg.host = "127.0.0.1";
    EXPECT_FALSE(cfg.isValid());

    cfg.port = 8080;
    EXPECT_TRUE(cfg.isValid());

    cfg.host.clear();
    EXPECT_FALSE(cfg.isValid());
}

TEST(TcpClientTest, InvalidConfigOrUnreachableEndpointLeavesDisconnected) {
    TcpClientConfig invalidCfg {};
    TcpClient clientInvalid(invalidCfg, &statelessRxCallback);
    EXPECT_FALSE(clientInvalid.isConnected());
    const std::byte b {0x41};
    EXPECT_FALSE(clientInvalid.send(&b, 1));

    // Reserve an ephemeral port by binding WITHOUT calling listen(), guaranteeing ECONNREFUSED
    // and preventing Linux ephemeral-port TCP self-connect.
    const int reservedFd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(reservedFd, 0);
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    ASSERT_EQ(::bind(reservedFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    socklen_t addrLen = sizeof(addr);
    ASSERT_EQ(::getsockname(reservedFd, reinterpret_cast<sockaddr*>(&addr), &addrLen), 0);
    const std::uint16_t nonListeningPort = ntohs(addr.sin_port);
    ASSERT_NE(nonListeningPort, 0);

    TcpClientConfig unreachableCfg {};
    unreachableCfg.host = "127.0.0.1";
    unreachableCfg.port = nonListeningPort;
    TcpClient clientUnreachable(unreachableCfg, &statelessRxCallback);
    EXPECT_FALSE(clientUnreachable.isConnected());
    ::close(reservedFd);
}

TEST(TcpClientTest, SendAndContextReceiveRoundTrip) {
    EphemeralTcpListener server;
    ASSERT_NE(server.port(), 0);

    std::string serverReceived {};
    std::thread serverThread([&]() {
        const int cfd = server.acceptClient();
        ASSERT_GE(cfd, 0);
        char buf[128] {};
        const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
        if (n > 0) {
            serverReceived.assign(buf, static_cast<std::size_t>(n));
            const char reply[] = "PONG-FROM-SERVER";
            (void)::send(cfd, reply, sizeof(reply) - 1, MSG_NOSIGNAL);
        }
        ::close(cfd);
    });

    RxCapture capture {};
    TcpClientConfig cfg {};
    cfg.host = "127.0.0.1";
    cfg.port = server.port();

    TcpClient client(cfg, &RxCapture::onData, &capture);
    ASSERT_TRUE(client.isConnected());

    const std::string msg = "PING-FROM-CLIENT";
    EXPECT_TRUE(client.send(reinterpret_cast<const std::byte*>(msg.data()), msg.size()));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (capture.size() < 16U && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    serverThread.join();
    EXPECT_EQ(serverReceived, "PING-FROM-CLIENT");
    EXPECT_EQ(capture.str(), "PONG-FROM-SERVER");
    EXPECT_TRUE(client.close());
}

TEST(TcpClientTest, ScatterGatherSendvTransmitsAllVectorsInOrder) {
    EphemeralTcpListener server;
    ASSERT_NE(server.port(), 0);

    std::string serverReceived {};
    std::thread serverThread([&]() {
        const int cfd = server.acceptClient();
        ASSERT_GE(cfd, 0);
        char buf[128] {};
        while (serverReceived.size() < 15U) {
            const ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) {
                break;
            }
            serverReceived.append(buf, static_cast<std::size_t>(n));
        }
        ::close(cfd);
    });

    TcpClientConfig cfg {};
    cfg.host = "127.0.0.1";
    cfg.port = server.port();
    cfg.spinPollRx = true;

    g_statelessBytesReceived.store(0, std::memory_order_relaxed);
    TcpClient client(cfg, &statelessRxCallback);
    ASSERT_TRUE(client.isConnected());

    const char part1[] = "HDR:";
    const char part2[] = "BODY-";
    const char part3[] = "123456";

    iovec iov[3] {};
    iov[0].iov_base = const_cast<char*>(part1);
    iov[0].iov_len = sizeof(part1) - 1;
    iov[1].iov_base = const_cast<char*>(part2);
    iov[1].iov_len = sizeof(part2) - 1;
    iov[2].iov_base = const_cast<char*>(part3);
    iov[2].iov_len = sizeof(part3) - 1;

    EXPECT_FALSE(client.sendv(nullptr, 3));
    EXPECT_FALSE(client.sendv(iov, 0));
    EXPECT_TRUE(client.sendv(iov, 3));

    serverThread.join();
    EXPECT_EQ(serverReceived, "HDR:BODY-123456");
    (void)client.close();
}

TEST(TcpClientTest, CallingCloseInsideReceiveCallbackDoesNotDeadlock) {
    EphemeralTcpListener server;
    ASSERT_NE(server.port(), 0);

    // The RX thread starts inside the TcpClient constructor, before capture.clientToClose is set:
    // send only once it is set, or the callback could see nullptr and never call close().
    std::atomic<bool> clientToCloseSet {false};

    std::thread serverThread([&]() {
        const int cfd = server.acceptClient();
        ASSERT_GE(cfd, 0);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!clientToCloseSet.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const char msg[] = "TRIGGER-CLOSE";
        (void)::send(cfd, msg, sizeof(msg) - 1, MSG_NOSIGNAL);
        ::close(cfd);
    });

    RxCapture capture {};
    TcpClientConfig cfg {};
    cfg.host = "127.0.0.1";
    cfg.port = server.port();

    TcpClient client(cfg, &RxCapture::onData, &capture);
    capture.clientToClose.store(&client, std::memory_order_release);
    clientToCloseSet.store(true, std::memory_order_release);
    ASSERT_TRUE(client.isConnected());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!capture.closedInsideCallback.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    EXPECT_TRUE(capture.closedInsideCallback.load(std::memory_order_acquire));
    EXPECT_FALSE(client.isConnected());

    // Owner thread joins the RX thread cleanly upon close()/destruction.
    (void)client.close();
    serverThread.join();
}
