#include <cstdint>
#include <fuzzer/FuzzedDataProvider.h>
#include "crow.h"

struct DummyHandler {
    void handle_url() {}
    int handle_header() { return 0; }
    void handle() {}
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

    // Connection::do_read() calls parser_.done() unconditionally, even when
    // feed() fails, so keep the same sequence here.
    bool complete = parser.feed(reinterpret_cast<const char*>(data), size);
    parser.done();
    if (complete) {
        crow::response res;
        app.handle_full(parser.req, res);
    }

    return 0;
}
