#include <cstdint>
#include <fuzzer/FuzzedDataProvider.h>
#include "crow.h"

struct DummyHandler {
    void handle_url() {}
    int handle_header() { return 0; }
    void handle() {}
    // Previously a no-op paired with parser_should_abort() hardcoded to
    // false, so the parser's own over-limit abort path (the on_body length
    // check that calls mark_payload_too_large() and stops the parser) had
    // zero fuzz coverage regardless of input: actually track the flag,
    // matching what Connection::mark_payload_too_large()/parser_should_abort()
    // do. This only fuzzes that parser-level abort; the app-level 413 HTTP
    // response (built in Connection::handle(), gated on payload_too_large_)
    // lives outside App::handle_full() and isn't exercised here - covered
    // instead by the app-level unit tests in max_body_size_tests.cpp.
    void mark_payload_too_large() { payload_too_large = true; }
    bool parser_should_abort() const { return payload_too_large; }
    size_t stream_threshold() { return 1024*1024; }

    bool payload_too_large = false;
};

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static crow::SimpleApp app;
    static bool initialized = false;
    if (!initialized) {
        CROW_ROUTE(app, "/test/<string>/<int>")
          ([](const crow::request& req, std::string a, int b)
           {
             return "OK";
           });
        CROW_ROUTE(app, "/json")
          ([](const crow::request& req)
           {
             auto j = crow::json::load(req.body);
             if (j) return "JSON";
             return "NOT JSON";
           });
        crow::logger::setLogLevel(crow::LogLevel::CRITICAL);
        initialized = true;
    }

    DummyHandler dummy;
    crow::HTTPParser<DummyHandler> parser(&dummy);
    // Set a small, deliberately fuzzable cap: max_body_size_ defaults to
    // unlimited, so the on_body length check (and the abort path it drives)
    // would never fire for any input otherwise.
    parser.set_max_body_size(64);

    // Connection::do_read() calls parser_.done() unconditionally, even when
    // feed() failed or aborted (e.g. the over-limit-body abort path, where
    // feed() returns false because on_body's callback stops the parser).
    // Gating done() on feed()'s return value would skip fuzzing that
    // unconditional-completion call entirely for every aborted input.
    bool complete = parser.feed(reinterpret_cast<const char*>(data), size);
    parser.done();
    if (complete) {
        crow::response res;
        app.handle_full(parser.req, res);
    }

    return 0;
}
