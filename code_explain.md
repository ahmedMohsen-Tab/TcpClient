# HTTP/2 Ultra-Low-Latency (ULL) Client — Code Explanation & Guide

This document explains **what this codebase does**, **how its queue-free architecture works**, **how to use it**, and **what callers need to take care of**—in plain, practical terms.

---

## 1. Big Picture (In Simple Words)

This project is a **direct, queue-free HTTP/2 cleartext (`h2c`) client** written in modern C++23 on Linux.

In **HTTP/2**, you open **one single TCP connection**, and send many requests concurrently as numbered **streams** (`Stream 1`, `Stream 3`, `Stream 5`, ...). Each request and response is split into small binary **frames** (`HEADERS`, `DATA`, `SETTINGS`, `PING`), which can arrive interleaved in any order.

`Http2Client` intentionally has **no internal request or byte queues**:
- Outbound requests go directly through `NgHttp2Engine` onto `TcpClient::send()`.
- Inbound bytes from `TcpClient`'s RX thread go directly into `NgHttp2Engine::feedData()`, which assembles responses in `StreamManager` and invokes your `ResponseCallback` immediately.
- If your upper layer (e.g. a 5G SBI Gateway) wants request queuing across multiple worker threads, **the caller owns that queue** outside `Http2Client`.

---

## 2. Architecture & Folder Structure

```text
code/
├── tcpConnection/             # Layer 1: Raw TCP Socket Layer
│   ├── UniqueFd.hpp           #   RAII wrapper that auto-closes POSIX file descriptors
│   ├── TcpClientConfig.hpp    #   Host, port, socket buffer sizes, quick-ack, spin-poll flags
│   └── tcpClient.hpp / .cpp   #   Opens TCP socket, sends bytes, runs 1 background RX thread
│
├── nghttp2/                   # Layer 2: HTTP/2 Framing Engine Layer
│   ├── IHttp2Engine.hpp       #   Pure C++ interface (hides all C nghttp2 functions)
│   └── nghttp2Engine.hpp/.cpp #   Talks to C libnghttp2 to pack/unpack binary HTTP/2 frames
│
├── Http2ClientConfig.hpp      # Layer 3: High-Level HTTP/2 Client Layer
├── Http2Request.hpp           #   Lightweight request struct (method, path, headers, body)
├── Http2Response.hpp          #   Decoded response container (status, headers, body)
├── StreamManager.hpp / .cpp   #   Assembles responses per streamId & calls your callback
├── Http2Client.hpp / .cpp     #   Main queue-free client connecting TcpClient + Engine + StreamManager
└── main.cpp                   #   Runnable CLI example
```

### Who Does What?
| Class | Easy One-Line Job Description |
| :--- | :--- |
| **`TcpClient`** | Moves raw bytes to and from the Linux network socket. Knows **nothing** about HTTP. |
| **`NgHttp2Engine`** | Translates between raw HTTP/2 binary frames (HPACK compression, `SETTINGS`, `DATA`) and C++ events. |
| **`StreamManager`** | Collects pieces of incoming responses by `streamId` and calls the right callback when a response finishes. |
| **`Http2Client`** | Wires `TcpClient`, `NgHttp2Engine`, and `StreamManager` together directly without internal queues. |

---

## 3. Internal Buffers & State Tables

Even though `Http2Client` has no application request/RX queues, three low-level protocol buffers/tables exist underneath:

### 1. `nghttp2` Outbound Frame Buffer + `StreamBodyBuffer` (`NgHttp2Engine`)
* When you call `m_engine.init()` or `m_engine.submitRequest()`, `nghttp2` formats binary frames (`CLIENT_MAGIC`, `SETTINGS`, `HEADERS`, `DATA`) in its internal outbound buffer.
* If a `POST` request includes a payload, `NgHttp2Engine` holds a `StreamBodyBuffer` copy until `nghttp2` finishes streaming `DATA` frames, freeing it automatically when the stream closes.
* `Http2Client::flushOutbound()` drains `m_engine.popOutboundData()` in a `while` loop directly into `TcpClient::send()`—both when sending a request **and** inside `handleRxData()` (so `SETTINGS` ACKs, `PING` ACKs, and `WINDOW_UPDATE` frames are sent back automatically).

### 2. `StreamManager` O(1) Direct-Indexed Slot Table (`m_slots[256]`)
* Because HTTP/2 responses can finish **out of order** (`Stream 3` finishing before `Stream 1`), `StreamManager` uses an array of `256` pre-allocated slots indexed in 1 bitwise instruction:
  ```cpp
  slotIndex = (streamId >> 1) & 255; // 1->0, 3->1, 5->2, ...
  ```
* During `init()`, every slot pre-reserves `4 KiB` for headers (`m_headerArena`) and `16 KiB` for payload bytes (`m_body`). On stream reuse, `reset()` clears lengths to `0` while keeping capacity allocated so normal responses do zero heap allocations.

### 3. Kernel Socket Buffers & `64 KiB` L2 Stack Read Buffer (`TcpClient`)
* `SO_RCVBUF` and `SO_SNDBUF` default to **`1 MiB` each** in the Linux kernel to absorb bursts.
* `TcpClient::run()` reads incoming bytes into a 64-byte-aligned `64 KiB` stack buffer and passes them straight to `Http2Client::onTcpDataReceived()`.

---

## 4. How to Use It in Your Code

```cpp
#include "Http2Client.hpp"
#include <atomic>
#include <iostream>

using namespace http2::client;   // every client type lives in this namespace

struct Context {
    std::atomic<bool> done {false};
};

void onResponse(void* userCtx, const Http2Response& resp) noexcept {
    auto* ctx = static_cast<Context*>(userCtx);
    std::cout << "Status: " << resp.statusCode << "\n"
              << "Body:   " << resp.bodyAsStringView() << "\n";
    ctx->done.store(true, std::memory_order_release);
}

int main() {
    Http2ClientConfig config {};
    config.tcpConfig.host = "127.0.0.1";
    config.tcpConfig.port = 8080;

    Http2Client client(config);
    if (!client.connect()) {
        return 1;
    }

    Http2Request req {};
    req.method = "POST";
    req.path = "/nsmf-pdusession/v1/sm-contexts";
    (void)req.addHeader("content-type", "application/json");
    req.setBody(R"({"dnn":"internet"})");

    Context ctx {};
    if (client.sendRequest(req, &onResponse, &ctx) < 0) {
        return 1;
    }

    while (!ctx.done.load(std::memory_order_acquire) && client.isConnected()) {
        // Wait or perform caller-side work
    }

    client.close();
    return 0;
}
```

### Building & Running
```bash
# Build ./bin/http2_client and ./bin/http2_unit_tests (needs GCC 13+, CMake 3.20+, and the
# nghttp2 submodule: git submodule update --init)
./build.sh

# Build and run all unit tests
./build.sh test

# Test against a local nghttpd server
/usr/sbin/nghttpd --no-tls -v --echo-upload 8080
./bin/http2_client 127.0.0.1 8080 /echo '{"hello":"5g-sbi"}'
```

---

### Using the Client from Another Project
`code/CMakeLists.txt` builds the client as the static library **`http2_client_lib`** (everything except `main.cpp`); `http2_client` and the unit tests link it. Another CMake project (e.g. the SBI layer or an NF such as the AMF) adds the `code` directory and links the library:
```cmake
add_subdirectory(path/to/TcpClient/code EXCLUDE_FROM_ALL)
target_link_libraries(my_nf PRIVATE http2_client_lib)
```
All client types are in `namespace http2::client`, so the client and `http2Server` (in `http2::server`) can be linked into the same program.

---

## 5. What the Caller Needs to Take Care Of!

1. **Caller Owns Any Request Queuing:**
   * `Http2Client` sends immediately when `sendRequest()` is called. If multiple producer threads in your 5G NF generate requests at high rates, place your own queue in the caller/gateway layer above `Http2Client`.
2. **`ResponseCallback` Runs Directly on the RX Path:**
   * Because there is no intermediate RX queue, `ResponseCallback` executes directly when the response finishes decoding on `TcpClient`'s RX thread. Keep your callback fast and non-blocking (or hand the decoded struct off to your NF's own event queue) so socket reading is never stalled.
   * `sendRequest()` may be called from any thread: one internal mutex serializes the HTTP/2 engine and the socket between your threads and the RX thread. Callbacks run with that mutex held, so a slow callback also delays `sendRequest()` on other threads.
   * A callback may call `sendRequest()`. Calling `close()` from a callback only stops the session; call `close()` again from your own thread (or destroy the client) to free it.
3. **Copy or Parse `Http2Response` Before Returning From Your Callback:**
   * `Http2Response` lives inside `StreamManager`'s reusable slot table and will be reused by future streams after your callback returns.
4. **`Http2Request` Strings Are Non-Owning Views (`std::string_view`):**
   * Keep request strings/payload buffers valid until `sendRequest()` returns.
5. **Lowercase Header Names Only:**
   * HTTP/2 (RFC 9113) requires lowercase header names (`"content-type"`, `"accept"`, `"3gpp-sbi-max-rsp-time"`).
6. **Capacity Limits:**
   * Max `256` concurrent open streams in `StreamManager`, max `28` custom headers in `Http2Request`, and max `64` response headers in `Http2Response`.
