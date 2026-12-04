#define CROW_ENABLE_DEBUG
#define CROW_LOG_LEVEL 0

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "catch2/catch_all.hpp"
#include "crow.h"
#include "crow/file_body_sink.h"

using namespace crow;

#ifdef CROW_USE_BOOST
namespace asio = boost::asio;
using asio_error_code = boost::system::error_code;
#else
using asio_error_code = asio::error_code;
#endif

#define LOCALHOST_ADDRESS "127.0.0.1"

#include "http_test_utils.h"
using namespace crow_test_utils;

namespace
{
    std::string read_all(const std::string& path)
    {
        std::ifstream in(path, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    bool directory_is_empty(const std::filesystem::path& path)
    {
        std::error_code ec;
        const auto it = std::filesystem::directory_iterator(path, ec);
        if (ec)
            return false;
        return it == std::filesystem::directory_iterator();
    }

    bool no_crow_body_files(const std::filesystem::path& path)
    {
        std::error_code ec;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(path, ec))
        {
            if (ec)
                return false;
            if (entry.is_regular_file() &&
                entry.path().filename().string().rfind("crow-body-", 0) == 0)
                return false;
        }
        return true;
    }

    struct TempDir
    {
        std::filesystem::path path;

        TempDir():
          path(std::filesystem::temp_directory_path() / ("crow-body-file-tests-" + utility::random_alphanum(12)))
        {
            std::filesystem::create_directories(path);
        }

        ~TempDir()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
            // Silently discarding a cleanup failure here would leak
            // "crow-body-file-tests-*" directories into the system temp
            // directory across runs with nothing pointing at why; WARN
            // (rather than CHECK/FAIL) is safe to call unconditionally from
            // a destructor and still surfaces it in the test output.
            if (ec)
                WARN("TempDir cleanup failed for " << path << ": " << ec.message());
        }
    };

    struct VectorSink : BodySink
    {
        std::shared_ptr<std::string> buf;
        bool write(const char* data, std::size_t length) override
        {
            buf->append(data, length);
            return true;
        }
        bool finish() override { return true; }
    };

    enum class SinkAction
    {
        Succeed,
        Fail,
        ThrowStd,
        // Throws something that is not a std::exception, to exercise the
        // sink's catch(...) boundary rather than a catch(std::exception&).
        ThrowNonStd
    };

    // The sink failure tests differ only in which call fails and how, so one
    // scripted sink replaces a class per combination.
    struct ScriptedSink : BodySink
    {
        SinkAction write_action = SinkAction::Succeed;
        SinkAction finish_action = SinkAction::Succeed;
        const char* exception_text = "sink operation blew up";

        static bool run(SinkAction action, const char* text)
        {
            switch (action)
            {
                case SinkAction::Succeed: return true;
                case SinkAction::Fail: return false;
                case SinkAction::ThrowStd: throw std::runtime_error(text);
                case SinkAction::ThrowNonStd: throw 42;
            }
            return true;
        }

        bool write(const char*, std::size_t) override { return run(write_action, exception_text); }
        bool finish() override { return run(finish_action, exception_text); }
    };

    BodySinkFactory scripted_sink(SinkAction write_action,
                                  SinkAction finish_action,
                                  const char* exception_text = "sink operation blew up")
    {
        return [=](const request&) {
            auto sink = std::make_unique<ScriptedSink>();
            sink->write_action = write_action;
            sink->finish_action = finish_action;
            sink->exception_text = exception_text;
            return sink;
        };
    }

    class LogCapture : public crow::ILogHandler
    {
    public:
        void log(const std::string& message, crow::LogLevel) override
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lines_.push_back(message);
        }

        bool contains(const std::string& needle)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return std::any_of(lines_.begin(), lines_.end(), [&needle](const std::string& line) {
                return line.find(needle) != std::string::npos;
            });
        }

    private:
        std::mutex mutex_;
        std::vector<std::string> lines_;
    };

    // Replaces the process-wide logger for the duration of a test. Use it
    // before starting the server: the failures are logged on its worker thread.
    class ScopedLogCapture
    {
    public:
        ScopedLogCapture():
          saved_level_(crow::logger::get_current_log_level())
        {
            crow::logger::setLogLevel(crow::LogLevel::Error);
            crow::logger::setHandler(&capture_);
        }

        ~ScopedLogCapture()
        {
            static crow::CerrLogHandler cerr_handler;
            crow::logger::setHandler(&cerr_handler);
            crow::logger::setLogLevel(saved_level_);
        }

        bool contains(const std::string& needle) { return capture_.contains(needle); }

    private:
        LogCapture capture_;
        crow::LogLevel saved_level_;
    };

    std::string trim_crlf(std::string s)
    {
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
            s.pop_back();
        return s;
    }
} // namespace

TEST_CASE("request_body_file", "[http][body_file]")
{
    TempDir dir;
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/memory")
      .methods("POST"_method)([](const request& req) {
          return std::string("memory:") + req.body;
      });

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([](const request& req) {
          auto* file = FileBodySink::from(req);
          if (!file)
              return std::string("nobody:") + req.body;
          return std::string("file:") + read_all(file->path());
      });

    CROW_ROUTE(app, "/keep")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([](const request& req) {
          auto* file = FileBodySink::from(req);
          if (!file)
              return std::string("nobody:") + req.body;
          file->keep();
          return file->path();
      });

    const auto custom_dir = dir.path / "route-dir";
    std::filesystem::create_directories(custom_dir);
    CROW_ROUTE(app, "/custom")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(custom_dir.string()))([](const request& req) {
          auto* file = FileBodySink::from(req);
          if (!file)
              return std::string("nobody:") + req.body;
          return file->path();
      });

    CROW_ROUTE(app, "/getfile")
      .body_sink(FileBodySink::factory(dir.path.string()))([](const request& req) {
          return FileBodySink::from(req) ? "file" : "nobody";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);
    const auto port = app.port();

    auto post = [&](const std::string& target, const std::string& payload,
                    const std::string& extra_headers = {}) {
        TestClient client(port);
        client.send(
          "POST " + target +
          " HTTP/1.1\r\n"
          "Host: localhost\r\n" +
          extra_headers +
          "Content-Length: " + std::to_string(payload.size()) +
          "\r\n"
          "\r\n");
        if (!payload.empty())
            client.send(payload.data(), payload.size());
        return client.receive();
    };

    const auto memory = post("/memory", "hello");
    CHECK(memory.find("HTTP/1.1 200") != std::string::npos);
    CHECK(http_body(memory) == "memory:hello");

    const std::string payload(64 * 1024, 'A');
    const auto uploaded = post("/upload", payload);
    REQUIRE(uploaded.find("HTTP/1.1 200") != std::string::npos);
    CHECK(http_body(uploaded) == "file:" + payload);

    const std::string binary(std::string("a") + '\0' + "b" + '\xff' + "c");
    const auto binary_response = post("/upload", binary);
    REQUIRE(binary_response.find("HTTP/1.1 200") != std::string::npos);
    CHECK(http_body(binary_response) == "file:" + binary);

    const auto empty = post("/upload", "");
    REQUIRE(empty.find("HTTP/1.1 200") != std::string::npos);
    CHECK(http_body(empty) == "nobody:");

    {
        TestClient client(port);
        client.send(
          "GET /getfile HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "\r\n");
        CHECK(http_body(client.receive()) == "nobody");
        CHECK(no_crow_body_files(dir.path));
    }

    {
        TestClient client(port);
        client.send(
          "GET /getfile HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 0\r\n"
          "\r\n");
        CHECK(http_body(client.receive()) == "nobody");
        CHECK(no_crow_body_files(dir.path));
    }

    {
        // An empty *chunked* body still counts as an incoming body and opens
        // the sink, unlike Content-Length: 0.
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Transfer-Encoding: chunked\r\n"
          "\r\n"
          "0\r\n\r\n");
        CHECK(http_body(client.receive()) == "file:");
    }

    {
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Transfer-Encoding: chunked\r\n"
          "\r\n"
          "5\r\nhello\r\n"
          "6\r\n world\r\n"
          "0\r\n\r\n");
        const auto response = client.receive();
        REQUIRE(response.find("HTTP/1.1 200") != std::string::npos);
        CHECK(http_body(response) == "file:hello world");
    }

    const auto continued = post("/upload", "ping", "Expect: 100-continue\r\n");
    REQUIRE(continued.find("100 Continue") != std::string::npos);
    REQUIRE(continued.find("HTTP/1.1 200") != std::string::npos);
    CHECK(http_body(continued) == "file:ping");

    {
        const auto response = post("/keep", "abc");
        const auto kept = trim_crlf(http_body(response));
        REQUIRE(std::filesystem::exists(kept));
        CHECK(read_all(kept) == "abc");
#ifndef _WIN32
        struct stat st {};
        REQUIRE(::stat(kept.c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == 0600);
#endif
        std::filesystem::remove(kept);
    }

    {
        const auto response = post("/custom", "Z");
        const auto custom_path = trim_crlf(http_body(response));
        CHECK(custom_path.find(custom_dir.string()) != std::string::npos);
    }

    {
        // Regression for a null-deref: a bodyless POST means the sink factory
        // never runs, so FileBodySink::from(req) returns nullptr. /keep and
        // /custom used to dereference it unconditionally (file->keep(),
        // FileBodySink::from(req)->path()) and crash; they must now degrade
        // like /upload does.
        const auto keep_empty = post("/keep", "");
        REQUIRE(keep_empty.find("HTTP/1.1 200") != std::string::npos);
        CHECK(http_body(keep_empty) == "nobody:");

        const auto custom_empty = post("/custom", "");
        REQUIRE(custom_empty.find("HTTP/1.1 200") != std::string::npos);
        CHECK(http_body(custom_empty) == "nobody:");
    }

    {
        // Keep-alive: two uploads reusing the same socket both work, and the
        // first upload's file is not disturbed by the second request.
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 4\r\n"
          "\r\n"
          "one!");
        const auto first = client.receive();
        CHECK(http_body(first) == "file:one!");
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 5\r\n"
          "\r\n"
          "two!!");
        const auto second = client.receive();
        CHECK(http_body(second) == "file:two!!");
    }

    const auto upload_path_resp = post("/keep", payload);
    const auto first_path = trim_crlf(http_body(upload_path_resp));
    const auto second_keep = post("/keep", "x");
    const auto second_path = trim_crlf(http_body(second_keep));
    CHECK(first_path != second_path);
    std::filesystem::remove(first_path);
    std::filesystem::remove(second_path);

    app.stop();
}

TEST_CASE("request_body_file keep() survives a copied request", "[http][body_file]")
{
    // Regression test for the copy trap: the flag that used to live on
    // `request` (persist_body_file_) was a plain bool copied by value, so
    // calling the "keep" operation on a copy never reached the parser's own
    // request and the file was deleted anyway. `body_sink` is a shared_ptr
    // now, so every copy shares the same underlying FileBodySink.
    TempDir dir;
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/keep-via-copy")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([](const request& req) {
          crow::request copy = req; // a distinct object, sharing body_sink
          FileBodySink::from(copy)->keep();
          return FileBodySink::from(req)->path();
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /keep-via-copy HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 3\r\n"
      "\r\n"
      "abc");
    const auto path = trim_crlf(http_body(client.receive()));
    REQUIRE(std::filesystem::exists(path));
    CHECK(read_all(path) == "abc");
    std::filesystem::remove(path);

    app.stop();
}

TEST_CASE("request_body_file deleted only after the full response is sent", "[http][body_file]")
{
    // Regression test: the file used to be unlinked as soon as the *first*
    // chunk of a streamed response was written (parser_.clear() ran inside
    // the per-chunk write helper), not after the whole response. Force the
    // streaming path with a body well above the default 1MiB threshold, then
    // pause the client mid-response (without finishing the read) and check
    // the file is still on disk while more of it is still in flight. The
    // response must be bigger than the host's tcp_wmem ceiling, or the
    // kernel can absorb the whole thing into its send buffer immediately -
    // completing the write (and unlinking the file) with nothing left "in
    // flight" even though the client only read a few bytes off the wire.
    // drain_test_payload_size() derives a size that comfortably exceeds this
    // host's actual tcp_wmem ceiling, rather than assuming a fixed constant
    // does (some CI hosts configure a much larger maximum).
    TempDir dir;
    SimpleApp app;
    app.max_body_size(1024 * 1024);
    app.stream_threshold(1024);

    const std::size_t response_body_size = drain_test_payload_size();
    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([response_body_size](const request&) {
          return std::string(response_body_size, 'R');
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 3\r\n"
      "\r\n"
      "abc");

    // Read the response headers one byte at a time so nothing beyond them is
    // consumed, note the advertised Content-Length, then read a small prefix
    // of the body and stop - leaving the server's write loop stalled with
    // most of the body still unsent. Bounded by an explicit deadline: on a
    // server error or closed connection, read_some would otherwise block
    // until the socket's own receive timeout and fail with a raw exception
    // instead of a clear assertion.
    std::string headers;
    const auto headers_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (headers.find("\r\n\r\n") == std::string::npos)
    {
        REQUIRE(std::chrono::steady_clock::now() < headers_deadline);
        headers += client.read_some(1);
    }
    const auto length_pos = headers.find("Content-Length:");
    REQUIRE(length_pos != std::string::npos);
    const auto content_length = static_cast<std::size_t>(std::stoull(headers.substr(length_pos + 15)));
    REQUIRE(content_length == response_body_size);

    const std::size_t prefix_size = 4096;
    client.read_some(prefix_size);

    // Evidence-based wait, not a fixed sleep: drain_test_payload_size()
    // sizes the response past this host's actual tcp_wmem ceiling, but a
    // host whose real ceiling exceeds even that derived size (or the 64MiB
    // fallback if /proc was unreadable) could have the kernel absorb the
    // rest of the response into its receive buffer well within a blind
    // sleep, finishing the write (and unlinking the file) with nothing left
    // "in flight" despite the client only having read a small prefix.
    // Poll socket_.available() (bytes already buffered, unconsumed) instead
    // of sleeping: only proceed to the file-survival check once there is
    // positive evidence - strictly fewer bytes ready than the rest of the
    // response - that the transfer is still genuinely in progress.
    std::size_t available = 0;
    const auto evidence_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < evidence_deadline)
    {
        available = client.available();
        if (prefix_size + available < content_length)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(prefix_size + available < content_length);

    CHECK_FALSE(directory_is_empty(dir.path));

    // Drain exactly the rest of this one response (no more, so a bound read
    // never blocks on the still-open keep-alive connection) so the server
    // can finish and the test can clean up.
    client.read_some(content_length - prefix_size);

    // The test's own title is "deleted only after the full response is
    // sent" - assert that half too, not just that the file survives while
    // in flight (checked above). Poll rather than check immediately: the
    // unlink happens after the write completion callback runs, which races
    // this thread.
    const auto deletion_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool empty = false;
    while (std::chrono::steady_clock::now() < deletion_deadline)
    {
        empty = directory_is_empty(dir.path);
        if (empty)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(empty);

    app.stop();
}

TEST_CASE("request_body_file_too_large", "[http][body_file]")
{
    TempDir dir;
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 9\r\n"
      "\r\n"
      "123456789");
    const auto response = client.receive();
    CHECK(response.find("HTTP/1.1 413") != std::string::npos);
    CHECK(response.find("Connection: close") != std::string::npos);
    CHECK_FALSE(handler_ran.load());

    // Poll rather than check immediately after receive(): the unlink runs
    // off the deferred rejection-write path, which races this thread. Same
    // margin as the chunked/disconnect siblings below.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool empty = false;
    while (std::chrono::steady_clock::now() < deadline)
    {
        empty = directory_is_empty(dir.path);
        if (empty)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(empty);

    app.stop();
}

TEST_CASE("request_body_file_too_large chunked, over limit on a sink route", "[http][body_file]")
{
    // The Content-Length fast path at headers-complete can't catch a chunked
    // body (the size isn't known yet), so this exercises the over-limit
    // check inside on_body, after the sink has already been opened.
    TempDir dir;
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Transfer-Encoding: chunked\r\n"
      "\r\n"
      "a\r\n0123456789\r\n"
      "0\r\n\r\n");
    const auto response = client.receive();
    CHECK(response.find("HTTP/1.1 413") != std::string::npos);
    CHECK(response.find("Connection: close") != std::string::npos);
    CHECK_FALSE(handler_ran.load());

    // 5s, not 2s: same CI-flake margin as the concurrent-upload/connectionCount polls elsewhere in this file.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool empty = false;
    while (std::chrono::steady_clock::now() < deadline)
    {
        empty = directory_is_empty(dir.path);
        if (empty)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(empty);

    app.stop();
}

TEST_CASE("request_body_file_too_large per-route max_body_size override governs a sink route", "[http][body_file]")
{
    // Combines a per-route .max_body_size() override with .body_sink(...) on
    // the same route: the app-wide default must not be what's enforced here.
    TempDir dir;
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(8);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .max_body_size(32)
      .body_sink(FileBodySink::factory(dir.path.string()))([&handler_ran](const request& req) {
          handler_ran = true;
          return std::string("file:") + read_all(FileBodySink::from(req)->path());
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);
    const auto port = app.port();

    // Over the app-wide default (8) but within the route's override (32):
    // must not be rejected by the app-wide cap.
    const std::string payload(16, 'A');
    {
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16\r\n\r\n" + payload);
        const auto response = client.receive();
        REQUIRE(response.find("HTTP/1.1 200") != std::string::npos);
        CHECK(http_body(response) == "file:" + payload);
        CHECK(handler_ran.load());
    }

    // Over the route's own override: must still be rejected, and the
    // already-opened sink file must be cleaned up.
    handler_ran = false;
    {
        const std::string oversized(40, 'B');
        TestClient client(port);
        client.send(
          "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 40\r\n\r\n" + oversized);
        const auto response = client.receive();
        CHECK(response.find("HTTP/1.1 413") != std::string::npos);
        CHECK_FALSE(handler_ran.load());
    }

    // 5s, not 2s: same CI-flake margin as the concurrent-upload/connectionCount polls elsewhere in this file.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool no_leftover = false;
    while (std::chrono::steady_clock::now() < deadline)
    {
        no_leftover = no_crow_body_files(dir.path);
        if (no_leftover)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(no_leftover);

    app.stop();
}

TEST_CASE("request_body_file_disconnect_cleans_up", "[http][body_file]")
{
    TempDir dir;
    std::atomic<bool> handler_ran{false};
    SimpleApp app;

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    {
        TestClient client(app.port());
        client.send(
          "POST /upload HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 64\r\n"
          "\r\n"
          "partial");
    }

    // 5s, not 2s: same CI-flake margin as the concurrent-upload/connectionCount polls elsewhere in this file.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool empty = false;
    while (std::chrono::steady_clock::now() < deadline)
    {
        empty = directory_is_empty(dir.path);
        if (empty)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(empty);
    CHECK_FALSE(handler_ran.load());

    app.stop();
}

TEST_CASE("request_body_sink", "[http][body_file]")
{
    auto buf = std::make_shared<std::string>();
    std::atomic<std::size_t> body_size{999};
    std::atomic<std::size_t> body_capacity{999};
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/sink")
      .methods("POST"_method)
      .body_sink([buf](const request&) {
          auto sink = std::make_unique<VectorSink>();
          sink->buf = buf;
          return sink;
      })([buf, &body_size, &body_capacity](const request& req) {
          body_size = req.body.size();
          body_capacity = req.body.capacity();
          return req.body.empty() ? *buf : req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    const std::string payload(32 * 1024, 'S');
    TestClient client(app.port());
    client.send(
      "POST /sink HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
      std::to_string(payload.size()) + "\r\n\r\n" + payload);
    CHECK(http_body(client.receive()) == payload);
    CHECK(body_size.load() == 0);
    CHECK(body_capacity.load() < payload.size());

    app.stop();
}

TEST_CASE("body_sink factory can read req.remote_ip_address for a per-peer policy", "[http][body_file]")
{
    // req.remote_ip_address is set (handle_header()) before the body_sink
    // factory runs, specifically so a factory can apply a per-peer policy
    // (e.g. only stream to disk for certain peers). Pin that it's actually
    // populated and non-empty by the time the factory sees it.
    std::atomic<bool> factory_ran{false};
    std::mutex seen_ip_mutex;
    std::string seen_ip;
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/sink")
      .methods("POST"_method)
      .body_sink([&factory_ran, &seen_ip_mutex, &seen_ip](const request& req) {
          factory_ran = true;
          {
              std::lock_guard<std::mutex> lock(seen_ip_mutex);
              seen_ip = req.remote_ip_address;
          }
          auto sink = std::make_unique<VectorSink>();
          sink->buf = std::make_shared<std::string>();
          return sink;
      })([](const request&) {
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /sink HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\nabc");
    CHECK(status_of(client.receive()) == 200);
    CHECK(factory_ran.load());
    {
        std::lock_guard<std::mutex> lock(seen_ip_mutex);
        CHECK(seen_ip == LOCALHOST_ADDRESS);
    }

    app.stop();
}

TEST_CASE("request_body_file does not reserve req.body", "[http][body_file]")
{
    TempDir dir;
    std::atomic<std::size_t> body_size{999};
    std::atomic<std::size_t> body_capacity{999};
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([&](const request& req) {
          body_size = req.body.size();
          body_capacity = req.body.capacity();
          return "ok";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    const std::string payload(64 * 1024, 'A');
    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: " +
      std::to_string(payload.size()) +
      "\r\n"
      "\r\n");
    client.send(payload.data(), payload.size());
    const auto response = client.receive();
    REQUIRE(response.find("HTTP/1.1 200") != std::string::npos);
    CHECK(body_size.load() == 0);
    CHECK(body_capacity.load() < payload.size());

    app.stop();
}

TEST_CASE("request_body_sink write failure is 500", "[http][body_file]")
{
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/sink")
      .methods("POST"_method)
      .body_sink(scripted_sink(SinkAction::Fail, SinkAction::Succeed))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /sink HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 4\r\n"
      "\r\n"
      "fail");
    const auto response = client.receive();
    CHECK(response.find("HTTP/1.1 500") != std::string::npos);
    CHECK(response.find("Connection: close") != std::string::npos);
    CHECK_FALSE(handler_ran.load());

    app.stop();
}

TEST_CASE("request_body_sink write failure lets a large in-flight upload finish writing before the 500 is read", "[http][body_file]")
{
    // Regression test: a client that writes its whole body before reading
    // must not see its write fail (e.g. with a broken pipe), even though the
    // sink itself rejects the upload (ScriptedSink::write() returns
    // false, well within the max_body_size cap - this is not an over-limit
    // body). The server must linger and keep draining the socket instead of
    // closing on unread bytes, which can RST a peer that is still mid-upload
    // and lose the response it already sent. A small payload (4 bytes, as in
    // the test above) cannot reproduce this: it needs to be big enough that
    // the client's blocking send() has to wait on the server to keep
    // reading, rather than completing into socket buffers before the server
    // has even reacted - drain_test_payload_size() derives a size that
    // comfortably exceeds this host's actual tcp_wmem ceiling, rather than
    // assuming a fixed constant does (some CI hosts configure a much larger
    // maximum). The cap is set to twice that so this stays within it.
    const std::size_t payload_size = drain_test_payload_size();
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(payload_size * 2);

    CROW_ROUTE(app, "/sink")
      .methods("POST"_method)
      .body_sink(scripted_sink(SinkAction::Fail, SinkAction::Succeed))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    const std::string payload(payload_size, 'x');
    TestClient client(app.port());
    const std::string http_request =
      "POST /sink HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: " +
      std::to_string(payload.size()) +
      "\r\n"
      "\r\n" +
      payload;

    REQUIRE_NOTHROW(client.send(http_request));
    const auto response = client.receive();
    CHECK(response.find("HTTP/1.1 500") != std::string::npos);
    CHECK_FALSE(handler_ran.load());

    app.stop();
}

TEST_CASE("request_body_sink finish failure sends one 500 and closes the connection", "[http][body_file]")
{
    // Regression test: on_message_complete()'s finish() failure marks the
    // request via body_error_status_, which makes parser_.feed() fail and
    // routes to do_read()'s body-error branch to call handle() exactly once
    // for the 500 - the normal on-success call to handle() (parser.h) must
    // not also run, or two status lines would land on one connection.
    // do_read()'s completion handler used to take the plain "else if
    // (close_connection_)" branch for a finish failure completing in a
    // single read - which neither closed the socket nor started the deadline
    // timer, relying on the Connection object happening to be destroyed once
    // nothing else referenced it. Pin all observable behavior in one server
    // and one request: the 500, the handler never running, no second
    // response, and the connection actually going away.
    SimpleApp app;
    app.max_body_size(1024 * 1024);
    std::atomic<bool> handler_ran{false};

    CROW_ROUTE(app, "/sink")
      .methods("POST"_method)
      .body_sink(scripted_sink(SinkAction::Succeed, SinkAction::Fail))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    const int baseline = crow::connectionCount;
    TestClient client(app.port());
    client.send(
      "POST /sink HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 4\r\n"
      "\r\n"
      "fail");
    const auto response = client.receive();
    CHECK(status_of(response) == 500);
    CHECK(response.find("Connection: close") != std::string::npos);
    CHECK_FALSE(handler_ran.load());

    // 5s, matching the CI-flake margin used elsewhere in this suite: this is
    // a negative check (no second response should arrive), so too short a
    // budget risks silently missing a delayed duplicate write rather than
    // flaking the test - widen it so the check is actually meaningful.
    const auto leftover = client.read_leftover(std::chrono::seconds(5));
    CHECK(leftover.empty());

    // 7s: the client never sends EOF here (it stays open through this poll),
    // so the connection can only close via linger_close()'s deadline timer -
    // the app's default 5s timeout - not by draining to EOF sooner. A poll
    // deadline equal to that 5s bound would race it with no margin; 7s
    // gives genuine slack over the server's own bound.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(7);
    while (crow::connectionCount > baseline && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(crow::connectionCount == baseline);

    app.stop();
}

TEST_CASE("request_body_sink a throwing write() or finish() is 500", "[http][body_file]")
{
    // Regression test: write()/finish() used to be called bare; an uncaught
    // exception unwound into the worker loop's catch(std::exception&),
    // logged "Worker Crash" and left the client with no response at all
    // (and a non-std::exception ended the worker thread silently).
    ScopedLogCapture logs;
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/throw-write")
      .methods("POST"_method)
      .body_sink(scripted_sink(SinkAction::ThrowStd, SinkAction::Succeed, "write blew up"))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    CROW_ROUTE(app, "/throw-finish")
      .methods("POST"_method)
      .body_sink(scripted_sink(SinkAction::Succeed, SinkAction::ThrowStd, "finish blew up"))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    CROW_ROUTE(app, "/throw-write-nonstd")
      .methods("POST"_method)
      .body_sink(scripted_sink(SinkAction::ThrowNonStd, SinkAction::Succeed))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);
    const auto port = app.port();

    auto post_fail = [&](const std::string& target) {
        TestClient client(port);
        client.send(
          "POST " + target +
          " HTTP/1.1\r\n"
          "Host: localhost\r\n"
          "Content-Length: 4\r\n"
          "\r\n"
          "fail");
        return client.receive();
    };

    for (const std::string target : {"/throw-write", "/throw-finish", "/throw-write-nonstd"})
    {
        handler_ran = false;
        const auto response = post_fail(target);
        CHECK(response.find("HTTP/1.1 500") != std::string::npos);
        CHECK(response.find("Connection: close") != std::string::npos);
        CHECK_FALSE(handler_ran.load());
    }

    // The server is still responsive: a throw doesn't take down the worker.
    TestClient probe(port);
    probe.send(
      "POST /throw-write HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 1\r\n"
      "\r\n"
      "x");
    CHECK(probe.receive().find("HTTP/1.1 500") != std::string::npos);

    CHECK(logs.contains("Request body sink write failed for /throw-write: write blew up"));
    CHECK(logs.contains("Request body sink finish failed for /throw-finish: finish blew up"));
    CHECK(logs.contains("Request body sink write failed for /throw-write-nonstd: unknown exception"));

    app.stop();
}

TEST_CASE("request_body_sink calling body_sink() again replaces the factory", "[http][body_file]")
{
    TempDir dir;
    auto buf = std::make_shared<std::string>();
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/last-wins")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))
      .body_sink([buf](const request&) {
          auto sink = std::make_unique<VectorSink>();
          sink->buf = buf;
          return sink;
      })([buf](const request&) {
          return *buf;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /last-wins HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 3\r\n"
      "\r\n"
      "abc");
    CHECK(http_body(client.receive()) == "abc");
    CHECK(directory_is_empty(dir.path));

    app.stop();
}

TEST_CASE("request_body_sink a factory returning nullptr keeps the body in req.body", "[http][body_file]")
{
    // A user factory declining (nullptr) is not an error: unlike the file
    // sink's own open failure, it means "use req.body as usual" for this
    // request.
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/maybe")
      .methods("POST"_method)
      .body_sink([](const request&) -> std::unique_ptr<BodySink> {
          return nullptr;
      })([&handler_ran](const request& req) {
          handler_ran = true;
          return std::string("memory:") + req.body;
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /maybe HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 5\r\n"
      "\r\n"
      "hello");
    const auto response = client.receive();
    CHECK(response.find("HTTP/1.1 200") != std::string::npos);
    CHECK(http_body(response) == "memory:hello");
    CHECK(handler_ran.load());

    app.stop();
}

TEST_CASE("request_body_sink a throwing factory is 500", "[http][body_file]")
{
    ScopedLogCapture logs;
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/throw")
      .methods("POST"_method)
      .body_sink([](const request&) -> std::unique_ptr<BodySink> {
          throw std::runtime_error("sink open");
      })([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /throw HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 4\r\n"
      "\r\n"
      "fail");
    const auto response = client.receive();
    CHECK(response.find("HTTP/1.1 500") != std::string::npos);
    CHECK(response.find("Connection: close") != std::string::npos);
    CHECK_FALSE(handler_ran.load());
    CHECK(logs.contains("Request body sink factory failed for /throw: sink open"));

    app.stop();
}

TEST_CASE("FileBodySink::factory rejects a directory that does not exist", "[http][body_file]")
{
    TempDir dir;
    const auto missing = dir.path / "does-not-exist";
    CHECK_THROWS_AS(FileBodySink::factory(missing.string()), std::filesystem::filesystem_error);

    const auto not_a_dir = dir.path / "not-a-dir";
    {
        std::ofstream out(not_a_dir);
        out << "x";
    }
    CHECK_THROWS_AS(FileBodySink::factory(not_a_dir.string()), std::filesystem::filesystem_error);
}

TEST_CASE("request_body_file per-request open failure is 500 and leaves no file", "[http][body_file]")
{
    // The directory exists (and is required to) when the route is set up;
    // simulate it disappearing before a request actually opens a file.
    ScopedLogCapture logs;
    TempDir dir;
    const auto vanishing = dir.path / "vanishing";
    std::filesystem::create_directories(vanishing);
    auto factory = FileBodySink::factory(vanishing.string());
    std::filesystem::remove(vanishing);

    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .body_sink(std::move(factory))([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 4\r\n"
      "\r\n"
      "fail");
    const auto response = client.receive();
    CHECK(response.find("HTTP/1.1 500") != std::string::npos);
    CHECK(response.find("Connection: close") != std::string::npos);
    CHECK_FALSE(handler_ran.load());
    CHECK_FALSE(std::filesystem::exists(vanishing));
    CHECK(logs.contains("Request body sink factory failed for /upload: crow::FileBodySink:"));

    app.stop();
}

TEST_CASE("request_body_file concurrent uploads get distinct paths", "[http][body_file]")
{
    TempDir dir;
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/keep")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([](const request& req) {
          auto* file = FileBodySink::from(req);
          file->keep();
          return file->path();
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);
    const auto port = app.port();

    TestClient a(port);
    TestClient b(port);
    a.send(
      "POST /keep HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 8\r\n"
      "\r\n"
      "AAAA");
    b.send(
      "POST /keep HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 8\r\n"
      "\r\n"
      "BBBB");

    // 5s, not 2s: a heavily loaded CI runner can take longer than 2s for
    // both concurrent uploads to land on disk, which would fail this purely
    // on scheduling, not on a real regression.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::size_t nfiles = 0;
    while (std::chrono::steady_clock::now() < deadline)
    {
        nfiles = 0;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dir.path, ec))
        {
            if (!ec && entry.is_regular_file())
                ++nfiles;
        }
        if (nfiles >= 2)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(nfiles >= 2);

    a.send("aaaa");
    b.send("bbbb");
    const auto path_a = trim_crlf(http_body(a.receive()));
    const auto path_b = trim_crlf(http_body(b.receive()));
    CHECK(path_a != path_b);
    CHECK(read_all(path_a) == "AAAAaaaa");
    CHECK(read_all(path_b) == "BBBBbbbb");
    std::filesystem::remove(path_a);
    std::filesystem::remove(path_b);

    app.stop();
}

TEST_CASE("request_body_file works on a Blueprint route", "[http][body_file]")
{
    TempDir dir;
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    Blueprint bp("files");
    CROW_BP_ROUTE(bp, "/upload")
      .methods("POST"_method)
      .body_sink(FileBodySink::factory(dir.path.string()))([](const request& req) {
          auto* file = FileBodySink::from(req);
          if (!file)
              return std::string("nobody:") + req.body;
          return std::string("file:") + read_all(file->path());
      });
    app.register_blueprint(bp);

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /files/upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Content-Length: 5\r\n"
      "\r\n"
      "hello");
    const auto response = client.receive();
    REQUIRE(response.find("HTTP/1.1 200") != std::string::npos);
    CHECK(http_body(response) == "file:hello");

    // The request owns the sink, so the file must be gone once the response
    // is complete and the parser has been cleared for the next request.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool empty = false;
    while (std::chrono::steady_clock::now() < deadline)
    {
        empty = no_crow_body_files(dir.path);
        if (empty)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(empty);

    app.stop();
}

TEST_CASE("request_body_file without Host is 400 and leaves no file", "[http][body_file]")
{
    // The sink factory runs at headers-complete, before handle() rejects an
    // HTTP/1.1 request without Host, so the file is opened and must be
    // removed again when the request is disposed of after the 400.
    TempDir dir;
    auto factory = FileBodySink::factory(dir.path.string());
    std::atomic<bool> factory_ran{false};
    std::atomic<bool> handler_ran{false};
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/upload")
      .methods("POST"_method)
      .body_sink([factory, &factory_ran](const request& req) {
          factory_ran = true;
          return factory(req);
      })([&handler_ran](const request&) {
          handler_ran = true;
          return "ran";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "POST /upload HTTP/1.1\r\n"
      "Content-Length: 4\r\n"
      "\r\n"
      "fail");
    const auto response = client.receive();
    CHECK(status_of(response) == 400);
    CHECK(factory_ran.load());
    CHECK_FALSE(handler_ran.load());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool empty = false;
    while (std::chrono::steady_clock::now() < deadline)
    {
        empty = no_crow_body_files(dir.path);
        if (empty)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(empty);

    app.stop();
}

TEST_CASE("request_body_file HEAD does not open a sink", "[http][body_file]")
{
    // HEAD falls back to the GET rule, but a request without a body must not
    // create the file the factory would open for GET.
    TempDir dir;
    auto factory = FileBodySink::factory(dir.path.string());
    std::atomic<bool> factory_ran{false};
    std::atomic<bool> handler_ran{false};
    std::atomic<bool> sink_was_null{false};
    SimpleApp app;
    app.max_body_size(1024 * 1024);

    CROW_ROUTE(app, "/upload")
      .methods("GET"_method)
      .body_sink([factory, &factory_ran](const request& req) {
          factory_ran = true;
          return factory(req);
      })([&](const request& req) {
          handler_ran = true;
          sink_was_null = (req.body_sink == nullptr);
          return "body";
      });

    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    REQUIRE(app.wait_for_server_start() == std::cv_status::no_timeout);

    TestClient client(app.port());
    client.send(
      "HEAD /upload HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "\r\n");
    const auto response = client.receive_headers();
    CHECK(status_of(response) == 200);
    CHECK(response.find("Content-Length: 4") != std::string::npos);
    CHECK(http_body(response).empty());
    CHECK_FALSE(factory_ran.load());
    CHECK(handler_ran.load());
    CHECK(sink_was_null.load());
    CHECK(no_crow_body_files(dir.path));

    app.stop();
}
