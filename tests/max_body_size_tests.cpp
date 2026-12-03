#define CROW_ENABLE_DEBUG
#define CROW_LOG_LEVEL 0

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

#include "catch2/catch_all.hpp"
#include "crow.h"
#include "crow/middlewares/cors.h"

using namespace crow;

#ifdef CROW_USE_BOOST
namespace asio = boost::asio;
using asio_error_code = boost::system::error_code;
#else
using asio_error_code = asio::error_code;
#endif

#define LOCALHOST_ADDRESS "127.0.0.1"

namespace
{
    // Finds the final (non-1xx) status line, skipping any interim 1xx lines
    // (e.g. "100 Continue") that may precede it. Returns npos if the data
    // seen so far doesn't yet contain one.
    std::size_t find_final_status_line(const std::string& data)
    {
        auto search_from = std::size_t{0};
        while (true)
        {
            const auto status_line = data.find("HTTP/1.1 ", search_from);
            if (status_line == std::string::npos)
                return std::string::npos;
            const auto code = std::atoi(data.c_str() + status_line + 9);
            if (code >= 100 && code < 200)
            {
                const auto header_end = data.find("\r\n\r\n", status_line);
                if (header_end == std::string::npos)
                    return std::string::npos;
                search_from = header_end + 4;
                continue;
            }
            return status_line;
        }
    }

    bool response_complete(const std::string& data)
    {
        const auto status_line = find_final_status_line(data);
        if (status_line == std::string::npos)
            return false;
        const auto header_end = data.find("\r\n\r\n", status_line);
        if (header_end == std::string::npos)
            return false;
        const auto length_pos = data.find("Content-Length:", status_line);
        if (length_pos == std::string::npos || length_pos > header_end)
            return true;
        const auto length = static_cast<std::size_t>(std::stoull(data.substr(length_pos + 15)));
        return data.size() >= header_end + 4 + length;
    }

    class TestClient
    {
    public:
        TestClient(uint16_t port):
          socket_(io_context_)
        {
            socket_.connect(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), port));
        }

        void send(const std::string& data)
        {
            asio::write(socket_, asio::buffer(data));
        }

        std::string receive()
        {
            std::string response;
            std::array<char, 65536> buffer{};
            // Must exceed the server's 5 s linger-drain bound (timeout_{5},
            // app.h) with real margin: a client deadline equal to the
            // server's own bound is a boundary tie that flakes under load.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            while (!response_complete(response))
            {
                REQUIRE(std::chrono::steady_clock::now() < deadline);
                asio_error_code ec;
                const auto n = socket_.read_some(asio::buffer(buffer), ec);
                if (ec)
                    break;
                response.append(buffer.data(), n);
            }
            return response;
        }

        // For responses whose Content-Length describes the body a GET would
        // return (HEAD), response_complete() would wait for bytes that never
        // arrive; stop at the end of the headers instead.
        std::string receive_headers()
        {
            std::string response;
            std::array<char, 65536> buffer{};
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            while (response.find("\r\n\r\n") == std::string::npos)
            {
                REQUIRE(std::chrono::steady_clock::now() < deadline);
                asio_error_code ec;
                const auto n = socket_.read_some(asio::buffer(buffer), ec);
                if (ec)
                    break;
                response.append(buffer.data(), n);
            }
            return response;
        }

    private:
        asio::io_context io_context_{};
        asio::ip::tcp::socket socket_;
    };

    int status_of(const std::string& response)
    {
        const auto status_line = find_final_status_line(response);
        if (status_line == std::string::npos)
            return 0;
        return std::atoi(response.c_str() + status_line + 9);
    }

    // A payload size guaranteed to exceed this host's TCP send-buffer
    // ceiling, for tests that need a blocking client write to genuinely wait
    // on the server draining the socket rather than completing into the
    // kernel's send buffer regardless of drain behavior - a fixed size that
    // isn't comfortably above the ceiling can't tell "the server drained it"
    // apart from "the server closed without draining and the write merely
    // fit in the buffer anyway". The default net.ipv4.tcp_wmem max varies by
    // host (observed as low as ~4 MiB, reported elsewhere as up to 6-16
    // MiB); 32 MiB stays safely above any of those.
    constexpr std::size_t kDrainSafePayloadSize = 32 * 1024 * 1024;
} // namespace

TEST_CASE("max_body_size advertised length", "[http][max_body_size]")
{
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([&handler_ran](const request& req) {
          handler_ran = true;
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    auto post = [&](const std::string& target, const std::string& payload,
                    const std::string& extra = {}) {
        TestClient client(port);
        client.send(
          "POST " + target +
          " HTTP/1.1\r\n"
          "Host: localhost\r\n" +
          extra +
          "Content-Length: " + std::to_string(payload.size()) +
          "\r\n"
          "\r\n" +
          payload);
        return client.receive();
    };

    SECTION("body of exactly max is accepted")
    {
        const auto resp = post("/upload", "12345678");
        CHECK(status_of(resp) == 200);
        CHECK(resp.find("12345678") != std::string::npos);
        CHECK(handler_ran);
    }

    SECTION("Content-Length above the cap is 413 at headers and does not run the handler")
    {
        handler_ran = false;
        const auto resp = post("/upload", "123456789");
        CHECK(status_of(resp) == 413);
        CHECK(resp.find("Connection: close") != std::string::npos);
        CHECK_FALSE(handler_ran);
    }

    SECTION("Expect 100-continue is not sent for an over-limit body")
    {
        handler_ran = false;
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Expect: 100-continue\r\n"
          "Content-Length: 5000000\r\n"
          "\r\n");
        const auto resp = client.receive();
        CHECK(resp.find("100 Continue") == std::string::npos);
        CHECK(status_of(resp) == 413);
        CHECK_FALSE(handler_ran);
    }

    SECTION("Expect 100-continue is sent for a within-cap body")
    {
        // Only the over-cap suppression case was pinned; without this, a
        // regression that stops sending 100 Continue for a perfectly valid,
        // under-limit body (which would make an RFC 7231 section 8.2
        // compliant client withhold the body and hang) would ship
        // undetected.
        handler_ran = false;
        const auto resp = post("/upload", "hello", "Expect: 100-continue\r\n");
        CHECK(resp.find("100 Continue") != std::string::npos);
        CHECK(status_of(resp) == 200);
        CHECK(resp.find("hello") != std::string::npos);
        CHECK(handler_ran);
    }

    SECTION("unmatched URL still applies the app limit")
    {
        handler_ran = false;
        const auto resp = post("/missing", std::string(100, 'x'));
        CHECK(status_of(resp) == 413);
        CHECK_FALSE(handler_ran);
    }

    SECTION("wrong method still applies the app limit")
    {
        handler_ran = false;
        TestClient client(port);
        client.send(
          "PUT /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 100\r\n"
          "\r\n" +
          std::string(100, 'x'));
        const auto resp = client.receive();
        CHECK(status_of(resp) == 413);
        CHECK_FALSE(handler_ran);
    }

    app.stop();
}

TEST_CASE("max_body_size slash redirect", "[http][max_body_size]")
{
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/probe/")
      .methods("POST"_method)([&handler_ran] {
          handler_ran = true;
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    TestClient client(app.port());
    client.send(
      "POST /probe HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 100\r\n"
      "\r\n" +
      std::string(100, 'x'));
    const auto resp = client.receive();
    CHECK(status_of(resp) == 413);
    CHECK_FALSE(handler_ran);

    app.stop();
}

TEST_CASE("max_body_size chunked accumulate", "[http][max_body_size]")
{
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([&handler_ran](const request&) {
          handler_ran = true;
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Transfer-Encoding: chunked\r\n"
      "\r\n"
      "5\r\nhello\r\n"
      "5\r\nworld\r\n"
      "0\r\n"
      "\r\n");
    const auto resp = client.receive();
    CHECK(status_of(resp) == 413);
    CHECK_FALSE(handler_ran);

    app.stop();
}

TEST_CASE("max_body_size chunked single oversized chunk rejects", "[http][max_body_size]")
{
    // Regression test for the `length > max_body_size_` branch of on_body:
    // a single chunk that already exceeds the cap on its own, as opposed to
    // "max_body_size chunked accumulate" above where no individual chunk
    // exceeds the limit but the cumulative total does.
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([&handler_ran](const request&) {
          handler_ran = true;
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Transfer-Encoding: chunked\r\n"
      "\r\n"
      "a\r\nhelloworld\r\n"
      "0\r\n"
      "\r\n");
    const auto resp = client.receive();
    CHECK(status_of(resp) == 413);
    CHECK_FALSE(handler_ran);

    app.stop();
}

TEST_CASE("max_body_size chunked accumulate under limit succeeds", "[http][max_body_size]")
{
    SimpleApp app;
    app.max_body_size(10);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Transfer-Encoding: chunked\r\n"
      "\r\n"
      "5\r\nhello\r\n"
      "0\r\n"
      "\r\n");
    const auto resp = client.receive();
    CHECK(status_of(resp) == 200);
    CHECK(resp.find("hello") != std::string::npos);

    app.stop();
}

TEST_CASE("max_body_size chunked body honors Expect: 100-continue", "[http][max_body_size]")
{
    // handle_header() decides whether to send "100 Continue" from
    // Content-Length before any body bytes are read, but a chunked request
    // has no Content-Length at all - only the "advertised length" test
    // above pins 100-continue, and only for a Content-Length body. Pin the
    // chunked case explicitly: the cap is enforced per-chunk via
    // body_bytes_ instead, and 100-continue must still be sent for it.
    SimpleApp app;
    app.max_body_size(10);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Expect: 100-continue\r\n"
      "\r\n"
      "5\r\nhello\r\n"
      "0\r\n"
      "\r\n");
    const auto resp = client.receive();
    CHECK(resp.find("100 Continue") != std::string::npos);
    CHECK(status_of(resp) == 200);
    CHECK(resp.find("hello") != std::string::npos);

    app.stop();
}

TEST_CASE("max_body_size chunked body over the cap still gets Expect: 100-continue before the 413", "[http][max_body_size]")
{
    // Regression coverage: a chunked request has no Content-Length, so
    // handle_header() can't know yet whether the body will exceed the cap -
    // the rejection is deferred to on_body() once the cumulative/per-chunk
    // total overflows. That means the interim "100 Continue" is written
    // unconditionally for chunked requests (see the test above), even ones
    // that turn out to be over the cap. An RFC 7231-compliant client with
    // Expect: 100-continue waits for that interim response before sending
    // its body; if a regression ever suppressed 100-continue for chunked
    // requests (e.g. by mistakenly wiring it to the same early check
    // Content-Length bodies use), such a client would wait forever for the
    // 100 Continue that never arrives, hang, and never receive its 413.
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Expect: 100-continue\r\n"
      "\r\n"
      "a\r\nhelloworld\r\n"
      "0\r\n"
      "\r\n");
    const auto resp = client.receive();
    CHECK(resp.find("100 Continue") != std::string::npos);
    CHECK(status_of(resp) == 413);

    app.stop();
}

TEST_CASE("max_body_size per-route override", "[http][max_body_size]")
{
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/small")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });
    CROW_ROUTE(app, "/large")
      .methods("POST"_method)
      .max_body_size(32)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    const std::string payload(16, 'A');
    {
        TestClient client(port);
        client.send(
          "POST /small HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16\r\n\r\n" + payload);
        CHECK(status_of(client.receive()) == 413);
    }
    {
        TestClient client(port);
        client.send(
          "POST /large HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16\r\n\r\n" + payload);
        CHECK(status_of(client.receive()) == 200);
    }

    app.stop();
}

TEST_CASE("max_body_size per-route override exact-cap boundary", "[http][max_body_size]")
{
    // Regression test: an off-by-one in the per-route comparison (`>=` vs
    // `>` against the override) would ship undetected without a test
    // exactly at the boundary - the existing per-route test above only uses
    // a payload well under the override.
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/large")
      .methods("POST"_method)
      .max_body_size(32)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    {
        const std::string payload(32, 'A');
        TestClient client(port);
        client.send(
          "POST /large HTTP/1.1\r\nHost: localhost\r\nContent-Length: 32\r\n\r\n" + payload);
        CHECK(status_of(client.receive()) == 200);
    }
    {
        const std::string payload(33, 'A');
        TestClient client(port);
        client.send(
          "POST /large HTTP/1.1\r\nHost: localhost\r\nContent-Length: 33\r\n\r\n" + payload);
        CHECK(status_of(client.receive()) == 413);
    }

    app.stop();
}

TEST_CASE("max_body_size per-route override on the first registered route", "[http][max_body_size]")
{
    // Regression test: rule_index 0 and 1 are reserved for "not found" and
    // RULE_SPECIAL_REDIRECT_SLASH (see RULE_SPECIAL_COUNT in routing.h). The
    // very first real route registered for a method must still get its own
    // override rather than being mistaken for one of those special indices.
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/first")
      .methods("POST"_method)
      .max_body_size(32)([](const request& req) {
          return req.body;
      });
    CROW_ROUTE(app, "/second")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    const std::string payload(16, 'A');
    {
        TestClient client(port);
        client.send(
          "POST /first HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16\r\n\r\n" + payload);
        CHECK(status_of(client.receive()) == 200);
    }
    {
        TestClient client(port);
        client.send(
          "POST /second HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16\r\n\r\n" + payload);
        CHECK(status_of(client.receive()) == 413);
    }

    app.stop();
}

TEST_CASE("max_body_size zero limit", "[http][max_body_size]")
{
    SimpleApp app;
    app.max_body_size(0);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return std::to_string(req.body.size());
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    SECTION("empty body is accepted")
    {
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 0\r\n"
          "\r\n");
        const auto resp = client.receive();
        CHECK(status_of(resp) == 200);
        // Not resp.find("0"): "0" already occurs in the "HTTP/1.1 200 OK"
        // status line, so that check stays green even if the echoed body is
        // dropped entirely. Pin the actual body instead.
        const auto header_end = resp.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(resp.substr(header_end + 4) == "0");
    }

    SECTION("any non-empty body is 413")
    {
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 1\r\n"
          "\r\n"
          "x");
        const auto resp = client.receive();
        CHECK(status_of(resp) == 413);
    }

    app.stop();
}

TEST_CASE("max_body_size default unlimited", "[http][max_body_size]")
{
    SimpleApp app;
    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return std::to_string(req.body.size());
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    const std::string payload(64 * 1024, 'B');
    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
      std::to_string(payload.size()) + "\r\n\r\n" + payload);
    const auto resp = client.receive();
    CHECK(status_of(resp) == 200);
    CHECK(resp.find("65536") != std::string::npos);

    app.stop();
}

TEST_CASE("max_body_size 413 runs after-handlers", "[http][max_body_size]")
{
    App<CORSHandler> app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([] {
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Origin: https://example.test\r\n"
      "Content-Length: 100\r\n"
      "\r\n" +
      std::string(100, 'x'));
    const auto resp = client.receive();
    CHECK(status_of(resp) == 413);
    CHECK(resp.find("Access-Control-Allow-Origin: *") != std::string::npos);

    app.stop();
}

TEST_CASE("max_body_size unlimited does not allocate advertised Content-Length", "[http][max_body_size]")
{
    SimpleApp app;
    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return std::to_string(req.body.size());
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    // Keep this socket open so handle_header actually sees the huge advertised
    // length. Closing immediately can hide a reserve() that only runs after
    // the server reads the headers.
    TestClient attacker(port);
    attacker.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 1125899906842624\r\n"
      "\r\n");

    // Poll instead of a single fixed sleep: on a loaded CI box, the server
    // thread may not have read the attacker's headers within a short fixed
    // delay. Retrying gives the header parse (and any offending reserve())
    // time to happen while still failing fast on a healthy server.
    std::string resp;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do
    {
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 4\r\n"
          "\r\n"
          "ping");
        resp = client.receive();
        if (status_of(resp) == 200)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    while (std::chrono::steady_clock::now() < deadline);
    CHECK(status_of(resp) == 200);
    CHECK(resp.find("4") != std::string::npos);

    app.stop();
}

TEST_CASE("max_body_size 413 skips before-handlers", "[http][max_body_size]")
{
    struct ProbeMiddleware
    {
        std::atomic<bool> before{false};
        std::atomic<bool> after{false};

        struct context
        {};

        void before_handle(request& /*req*/, response& /*res*/, context& /*ctx*/)
        {
            before = true;
        }

        void after_handle(request& /*req*/, response& /*res*/, context& /*ctx*/)
        {
            after = true;
        }
    };

    App<ProbeMiddleware> app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([] {
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 100\r\n"
      "\r\n" +
      std::string(100, 'x'));
    const auto resp = client.receive();
    CHECK(status_of(resp) == 413);

    auto& probe = app.get_middleware<ProbeMiddleware>();
    CHECK_FALSE(probe.before.load());
    CHECK(probe.after.load());

    probe.before = false;
    probe.after = false;
    TestClient ok_client(app.port());
    ok_client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 4\r\n"
      "\r\n"
      "abcd");
    CHECK(status_of(ok_client.receive()) == 200);
    CHECK(probe.before.load());
    CHECK(probe.after.load());

    app.stop();
}

TEST_CASE("max_body_size over-limit upload can still be written and the 413 read back", "[http][max_body_size]")
{
    // Regression test: a client that writes its whole over-limit body before
    // reading must not see its write fail (e.g. with ECONNRESET). The server
    // must linger and keep draining the socket instead of closing on unread
    // bytes, which can RST a peer that is still mid-upload and lose the
    // response it already sent. A small payload cannot reproduce this: it
    // needs to be big enough that the blocking write below has to wait on
    // the server to keep reading, rather than completing into socket buffers
    // before the server has even reacted - see kDrainSafePayloadSize.
    SimpleApp app;
    app.max_body_size(1024);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    const std::string payload(kDrainSafePayloadSize, 'x');
    TestClient client(port);
    const std::string request =
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: " +
      std::to_string(payload.size()) +
      "\r\n"
      "\r\n" +
      payload;

    REQUIRE_NOTHROW(client.send(request));
    CHECK(status_of(client.receive()) == 413);

    app.stop();
}

TEST_CASE("max_body_size 413 lingers instead of closing even with a small stream_threshold", "[http][max_body_size]")
{
    // Regression test: complete_request() has two response-writing paths,
    // chosen by stream_threshold(), and do_write_general()'s streamed branch
    // used to shut the socket down outright once close_connection_ was set -
    // including for the 413 response itself - racing ahead of do_read()'s
    // linger_close() drain. The default-sized threshold (1 MiB) never routes
    // a small 413 body through the streamed path, so the race was latent
    // unless an app set a small stream_threshold(); this pins it down
    // explicitly.
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(8);
    app.stream_threshold(1); // force even the tiny 413 body through the streamed path

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([&handler_ran](const request& req) {
          handler_ran = true;
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    TestClient client(port);
    // Headers only, declaring a body well over the cap that the client sends next.
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: " +
      std::to_string(kDrainSafePayloadSize) +
      "\r\n"
      "\r\n");
    const auto resp = client.receive();
    CHECK(status_of(resp) == 413);
    CHECK_FALSE(handler_ran);

    // The client can still write its whole declared body without the write
    // failing (broken pipe / connection reset), because the server drains
    // instead of closing on unread bytes. Sized via kDrainSafePayloadSize so
    // the write can't fit entirely into the kernel send buffer regardless of
    // whether the server is actually draining it.
    const std::string payload(kDrainSafePayloadSize, 'x');
    REQUIRE_NOTHROW(client.send(payload));

    app.stop();
}

TEST_CASE("max_body_size linger-drain releases a client that stalls mid-body", "[http][max_body_size]")
{
    // Regression test for the deadline-bounded side of linger_close(), not
    // the peer-closes side already covered by the "does not leak the
    // connection" test below: a client that receives the 413 and then goes
    // silent (no more data, doesn't close) must still be released once
    // start_deadline()'s timer fires, not left open indefinitely. Uses
    // app.timeout(1) so the test doesn't have to wait out the 5s default.
    SimpleApp app;
    app.max_body_size(8);
    app.timeout(1);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    const int baseline = crow::connectionCount;
    TestClient client(port);
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 100\r\n"
      "\r\n"
      "0123456789"); // partial body, well under the declared 100 bytes
    CHECK(status_of(client.receive()) == 413);

    // Deliberately silent from here: no more data, socket left open. Only
    // the deadline timer (not a peer close/EOF) should end the drain.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (crow::connectionCount > baseline && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(crow::connectionCount == baseline);

    app.stop();
}

TEST_CASE("max_body_size small over-limit response does not leak the connection", "[http][max_body_size]")
{
    // Regression test: a 413 for a body small enough to use the sync write
    // path (not the streamed/large-body path) must still result in the
    // connection being closed promptly once the client goes away, rather
    // than being left open waiting for a read that will never complete.
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    const int baseline = crow::connectionCount;
    {
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 18\r\n"
          "\r\n"
          "012345678901234567");
        CHECK(status_of(client.receive()) == 413);
    } // client socket closes here

    // Must exceed the server's 5 s linger-drain bound with margin, or a
    // slow/loaded CI run can time out this poll before the server's own
    // (correct) drain-then-close completes. 1 s of margin proved too thin
    // for a loaded CI box; match TestClient::receive()'s own 8 s deadline
    // (5 s bound + 3 s margin) above, rather than a smaller ad hoc value.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (crow::connectionCount > baseline && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(crow::connectionCount == baseline);

    app.stop();
}

TEST_CASE("max_body_size applies to an unmatched HEAD/OPTIONS request", "[http][max_body_size]")
{
    // Regression test: handle_initial() used to answer an unmatched HEAD or
    // OPTIONS with a bare 404 at URL time, before headers even finished
    // parsing, so the max_body_size check never ran - risking an RST on a
    // peer still mid-upload instead of a 413 + drain. Unmatched HEAD/OPTIONS
    // now defer via found->catch_all, just like an unmatched POST/other
    // method, so the cap and linger-drain apply here too.
    SimpleApp app;
    app.max_body_size(8);

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    // See kDrainSafePayloadSize: must stay bigger than the kernel's TCP
    // send-buffer ceiling, or REQUIRE_NOTHROW(client.send(...)) below can't
    // tell "the server drained it" apart from "the server closed without
    // draining and the write merely completed into the buffer anyway."
    const std::string drain_payload(kDrainSafePayloadSize, 'x');

    {
        TestClient client(port);
        client.send(
          "HEAD /missing HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: " +
          std::to_string(drain_payload.size()) +
          "\r\n"
          "\r\n");
        const auto resp = client.receive();
        CHECK(status_of(resp) == 413);
        CHECK(resp.find("Connection: close") != std::string::npos);
        CHECK(resp.find("Content-Length: 0") != std::string::npos);
        const auto header_end = resp.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(resp.size() == header_end + 4); // no body after the headers

        // The client can still write its whole declared body without the
        // write failing (broken pipe / connection reset), because the
        // server drains instead of closing on unread bytes.
        REQUIRE_NOTHROW(client.send(drain_payload));
    }
    {
        TestClient client(port);
        client.send(
          "OPTIONS /missing HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: " +
          std::to_string(drain_payload.size()) +
          "\r\n"
          "\r\n");
        const auto resp = client.receive();
        CHECK(status_of(resp) == 413);
        CHECK(resp.find("Connection: close") != std::string::npos);
        // Unlike HEAD, OPTIONS gets a normal 413 body - pin it, not just the
        // status/close header. write_header_into_buffer() (http_response.h)
        // fills an empty body from the canned status-line text itself
        // (statusCodes[413].substr(9)), so the body is "413 Payload Too
        // Large\r\n", not a bare "Payload Too Large" - verified against the
        // actual response rather than assumed.
        const auto header_end = resp.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(resp.find("Content-Length: 23") != std::string::npos);
        CHECK(resp.substr(header_end + 4) == "413 Payload Too Large\r\n");

        REQUIRE_NOTHROW(client.send(drain_payload));
    }

    app.stop();
}

TEST_CASE("max_body_size app-level cap re-applies on a 2nd keep-alive request", "[http][max_body_size]")
{
    // Regression test: the cap is applied via parser_.set_max_body_size()
    // in handle_header(), called fresh per request - reusing one socket for
    // two full requests pins that the 2nd request doesn't inherit an
    // unlimited (or otherwise stale) cap left over from parser_.clear()/
    // reset() after the 1st.
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    TestClient client(port);

    client.send(
      "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nhello");
    const auto first = client.receive();
    CHECK(status_of(first) == 200);
    CHECK(first.find("hello") != std::string::npos);

    const std::string payload(9, 'A');
    client.send(
      "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 9\r\n\r\n" + payload);
    CHECK(status_of(client.receive()) == 413);

    app.stop();
}

TEST_CASE("HEAD to an unmatched route does not poison a reused keep-alive connection", "[http][max_body_size]")
{
    // Regression test for response::clear() not resetting skip_body /
    // manual_length_header: an unmatched HEAD is answered via the deferred
    // 404 path (res.skip_body = true, set in handle_initial()), on a
    // keep-alive connection, well under any body cap so the connection
    // isn't closed. If either flag survived into the next request on the
    // same socket, a later normal POST's response could come back with no
    // (or a wrong) Content-Length header, or with its body silently dropped.
    SimpleApp app;

    CROW_ROUTE(app, "/echo")
      .methods("POST"_method)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    TestClient client(port);

    client.send(
      "HEAD /missing HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "\r\n");
    const auto head_resp = client.receive();
    CHECK(status_of(head_resp) == 404);
    CHECK(head_resp.find("Connection: close") == std::string::npos);
    // Pin the HEAD 404's own body-setup, not just its status/keep-alive:
    // write_header_into_buffer()'s auto-body fill is itself gated on
    // !skip_body (http_response.h), so a HEAD response never generates the
    // canned status-line body in the first place and reports
    // Content-Length: 0, rather than the length a GET would have sent
    // (that stricter RFC 7231 3.1 behavior is a pre-existing framework
    // trait, not something this PR changes - pinned here as-is).
    CHECK(head_resp.find("Content-Length: 0") != std::string::npos);
    {
        const auto header_end = head_resp.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(head_resp.size() == header_end + 4); // no body after the headers
    }

    const std::string payload = "hello world";
    client.send(
      "POST /echo HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: " +
      std::to_string(payload.size()) +
      "\r\n"
      "\r\n" +
      payload);
    const auto post_resp = client.receive();
    CHECK(status_of(post_resp) == 200);
    CHECK(post_resp.find("Content-Length: " + std::to_string(payload.size())) != std::string::npos);
    CHECK(post_resp.find(payload) != std::string::npos);

    app.stop();
}

TEST_CASE("a handler calling res.clear() keeps a HEAD response bodyless", "[http][max_body_size]")
{
    // Regression test for response::clear() resetting skip_body and
    // manual_length_header: both describe the request (a HEAD response must
    // not carry a body) rather than the response payload, so clearing a
    // response inside a handler must not turn the HEAD response into one
    // with a body.
    SimpleApp app;

    CROW_ROUTE(app, "/clear")
      .methods("GET"_method)([](const request&, response& res) {
          res.clear();
          res.write("x");
          res.end();
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    TestClient client(port);

    client.send(
      "HEAD /clear HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "\r\n");
    const auto head_resp = client.receive_headers();
    CHECK(status_of(head_resp) == 200);
    CHECK(head_resp.find("Content-Length: 1") != std::string::npos);
    {
        const auto header_end = head_resp.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(head_resp.size() == header_end + 4); // no body on a HEAD response
    }

    client.send(
      "GET /clear HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "\r\n");
    const auto get_resp = client.receive();
    CHECK(status_of(get_resp) == 200);
    CHECK(get_resp.find("Content-Length: 1") != std::string::npos);
    {
        const auto header_end = get_resp.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(get_resp.substr(header_end + 4) == "x");
    }

    app.stop();
}

TEST_CASE("max_body_size applies to a matched-route HEAD/OPTIONS request", "[http][max_body_size]")
{
    // Like the unmatched case above, a HEAD/OPTIONS request that matches a
    // route reaches the max_body_size check in handle_header(). A HEAD 413
    // must still carry no body (skip_body set explicitly in the 413 branch,
    // not left to accident), while OPTIONS gets a normal 413 body.
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("GET"_method)([] {
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    {
        TestClient client(port);
        client.send(
          "HEAD /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 100\r\n"
          "\r\n");
        const auto resp = client.receive();
        CHECK(status_of(resp) == 413);
        CHECK(resp.find("Connection: close") != std::string::npos);
        CHECK(resp.find("Content-Length: 0") != std::string::npos);
        const auto header_end = resp.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(resp.size() == header_end + 4); // no body after the headers
    }
    {
        TestClient client(port);
        client.send(
          "OPTIONS /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 100\r\n"
          "\r\n");
        const auto resp = client.receive();
        CHECK(status_of(resp) == 413);
        CHECK(resp.find("Connection: close") != std::string::npos);
        // Unlike HEAD, OPTIONS gets a normal 413 body - pin it too.
        const auto header_end = resp.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(resp.find("Content-Length: 23") != std::string::npos);
        CHECK(resp.substr(header_end + 4) == "413 Payload Too Large\r\n");
    }
    {
        // Under-limit OPTIONS to a matched route must still get the normal
        // auto-generated response (204 + Allow, absent
        // CROW_RETURNS_OK_ON_HTTP_OPTIONS_REQUEST) - the cap must not
        // interfere with a request that doesn't exceed it.
        TestClient client(port);
        client.send(
          "OPTIONS /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 0\r\n"
          "\r\n");
        const auto resp = client.receive();
        CHECK(status_of(resp) == 204);
        CHECK(resp.find("Allow: OPTIONS, HEAD, GET") != std::string::npos);
    }

    app.stop();
}

TEST_CASE("Expect: 100-continue does not downgrade a deferred 404/405 to 200", "[http][max_body_size]")
{
    // Regression test: handle_header()'s "100 Continue" write went through
    // do_write_sync(), which used to unconditionally clear res - wiping out
    // the 404/405 that handle_initial() had already recorded on res (with
    // catch_all = true, no res.end() yet) for an unmatched route/method,
    // deferred so the max_body_size cap and linger-drain can still apply to
    // it (see "unmatched URL still applies the app limit" above). Without a
    // guard on that clear, both requests below get 200 OK instead.
    SimpleApp app;
    app.max_body_size(1000);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)([] {
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    SECTION("unmatched URL")
    {
        TestClient client(port);
        client.send(
          "POST /missing HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Expect: 100-continue\r\n"
          "Content-Length: 5\r\n"
          "\r\n"
          "hello");
        const auto resp = client.receive();
        CHECK(resp.find("100 Continue") != std::string::npos);
        CHECK(status_of(resp) == 404);
    }

    SECTION("wrong method on a matched route")
    {
        TestClient client(port);
        client.send(
          "PUT /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Expect: 100-continue\r\n"
          "Content-Length: 5\r\n"
          "\r\n"
          "hello");
        const auto resp = client.receive();
        CHECK(resp.find("100 Continue") != std::string::npos);
        CHECK(status_of(resp) == 405);
    }

    app.stop();
}

TEST_CASE("max_body_size per-route override applies to a matched-route OPTIONS request", "[http][max_body_size]")
{
    // Regression test: handle_initial()'s matched-OPTIONS branch left
    // found->rule_index/method at their defaults, so effective_max_body_size()
    // always fell back to the app-wide cap for OPTIONS - silently ignoring a
    // tighter per-route .max_body_size() override that the same route
    // enforces for its other methods.
    SimpleApp app;
    app.max_body_size(1000);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .max_body_size(10)([](const request& req) {
          return req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    SECTION("over the route's override, under the app cap, is rejected")
    {
        TestClient client(port);
        const std::string payload(500, 'x'); // > 10 (route override), < 1000 (app default)
        client.send(
          "OPTIONS /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: " +
          std::to_string(payload.size()) + "\r\n"
                                            "\r\n" +
          payload);
        CHECK(status_of(client.receive()) == 413);
    }

    SECTION("within the route's override still gets the normal auto-response")
    {
        TestClient client(port);
        const std::string payload(5, 'x');
        client.send(
          "OPTIONS /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: " +
          std::to_string(payload.size()) + "\r\n"
                                            "\r\n" +
          payload);
        const auto resp = client.receive();
        CHECK(status_of(resp) == 204);
        CHECK(resp.find("Allow: OPTIONS, HEAD, POST") != std::string::npos);
    }

    app.stop();
}

TEST_CASE("max_body_size per-route override on matched OPTIONS honors the smallest across multiple methods", "[http][max_body_size]")
{
    // Regression coverage: the test above only registers one method (POST)
    // on the URL, so it can't tell apart "walks every matched method" from
    // "only looks at the first/last one" - the smallest_override loop in
    // handle_initial()'s matched-OPTIONS branch (routing.h) iterates every
    // HTTPMethod that matches this URL and keeps the minimum override seen.
    // Pin the multi-method case directly: two rules on the same URL with
    // different overrides, where OPTIONS must be capped at the tighter of
    // the two regardless of which method's rule the walk visits first.
    SimpleApp app;
    app.max_body_size(1000);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .max_body_size(10)([](const request& req) {
          return req.body;
      });
    CROW_ROUTE(app, "/upload")
      .methods("GET"_method)
      .max_body_size(4)([]() {
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    SECTION("over the tighter (GET's) override, under POST's, is still rejected")
    {
        TestClient client(port);
        const std::string payload(5, 'x'); // > 4 (GET override), <= 10 (POST override)
        client.send(
          "OPTIONS /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: " +
          std::to_string(payload.size()) + "\r\n"
                                            "\r\n" +
          payload);
        CHECK(status_of(client.receive()) == 413);
    }

    SECTION("within the tighter override still gets the normal auto-response")
    {
        TestClient client(port);
        const std::string payload(3, 'x');
        client.send(
          "OPTIONS /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: " +
          std::to_string(payload.size()) + "\r\n"
                                            "\r\n" +
          payload);
        const auto resp = client.receive();
        CHECK(status_of(resp) == 204);
        CHECK(resp.find("Allow: OPTIONS, HEAD, GET, POST") != std::string::npos);
    }

    app.stop();
}

TEST_CASE("max_body_size applies to a catchall route", "[http][max_body_size]")
{
    // Regression coverage: effective_max_body_size()'s catch_all branch
    // returns found.max_body_size_override.value_or(app_default) - for a
    // genuine catchall dispatch (no per-route override concept applies)
    // this documents/pins that the app-wide cap always governs catchall
    // routes. Nothing in the diff registered an actual CROW_CATCHALL_ROUTE,
    // so this behavior - security-relevant, since a regression here would
    // silently re-allow unlimited bodies on catchall routes - was unpinned.
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(8);

    CROW_CATCHALL_ROUTE(app)([&handler_ran](const request&, response& res) {
        handler_ran = true;
        res.code = 200;
    });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    const auto port = app.port();

    TestClient client(port);
    const std::string payload(100, 'x');
    client.send(
      "POST /unmatched HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: " +
      std::to_string(payload.size()) + "\r\n"
                                        "\r\n" +
      payload);
    CHECK(status_of(client.receive()) == 413);
    CHECK_FALSE(handler_ran);

    app.stop();
}

TEST_CASE("max_body_size applies to a within-limit wrong-method request", "[http][max_body_size]")
{
    // Regression test: only the over-limit wrong-method path ("wrong method
    // still applies the app limit" above) was pinned. A within-limit body on
    // a wrong-method request should still be read into req.body before the
    // deferred 405 is written via the catch-all path.
    struct BodyCaptureMiddleware
    {
        std::mutex mutex;
        std::string captured_body;

        struct context
        {};

        void before_handle(request& req, response& /*res*/, context& /*ctx*/)
        {
            std::lock_guard<std::mutex> lock(mutex);
            captured_body = req.body;
        }

        void after_handle(request& /*req*/, response& /*res*/, context& /*ctx*/) {}
    };

    App<BodyCaptureMiddleware> app;
    app.max_body_size(1000);

    CROW_ROUTE(app, "/upload")
      .methods("GET"_method)([] {
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 5\r\n"
      "\r\n"
      "hello");
    const auto resp = client.receive();
    CHECK(status_of(resp) == 405);

    auto& probe = app.get_middleware<BodyCaptureMiddleware>();
    std::string captured_body;
    {
        std::lock_guard<std::mutex> lock(probe.mutex);
        captured_body = probe.captured_body;
    }
    CHECK(captured_body == "hello");

    app.stop();
}

TEST_CASE("SocketAdaptor guards double-close and post-close shutdown", "[http][max_body_size]")
{
    // linger_close()/do_linger_read() and start_deadline()'s expiry
    // callback can both end up calling close()/shutdown_*() on the same
    // adaptor once a connection is already torn down. Each of these guards
    // itself with is_open(), but nothing previously exercised the guard
    // directly - only indirectly, through timing-dependent integration
    // tests that may or may not race two teardown paths against each
    // other. Pin the guard itself.
    asio::io_context io;
    crow::SocketAdaptor adaptor(io, nullptr);
    adaptor.raw_socket().open(asio::ip::tcp::v4());
    REQUIRE(adaptor.is_open());

    adaptor.close();
    CHECK_FALSE(adaptor.is_open());

    // A 2nd close(), and any shutdown_*() call after close(), must be a
    // no-op guarded by is_open() rather than operating on an
    // already-closed descriptor a second time.
    //
    // Caveat: CHECK_NOTHROW below cannot actually pin the is_open() guards
    // themselves. SocketAdaptor's close()/shutdown_*() always call asio's
    // error_code-taking overloads internally and discard the resulting ec,
    // and those overloads never throw on an already-closed descriptor
    // either (empirically confirmed: calling them directly, unguarded,
    // still doesn't throw - it just sets a discarded ec). So a future
    // change that deletes the is_open() checks would still pass every
    // assertion here. Pinning the guards for real would require exposing
    // the discarded ec through the adaptor's API purely for testability,
    // which isn't worth it for what the guards actually protect against
    // (an unnecessary syscall on an already-invalid descriptor, not a
    // crash). Kept as smoke coverage that repeated calls stay safe.
    CHECK_NOTHROW(adaptor.close());
    CHECK_NOTHROW(adaptor.shutdown_write());
    CHECK_NOTHROW(adaptor.shutdown_read());
    CHECK_NOTHROW(adaptor.shutdown_readwrite());
    CHECK_FALSE(adaptor.is_open());
}
