#define CROW_ENABLE_DEBUG
#define CROW_LOG_LEVEL 0
#include <sys/stat.h>

#include <exception>
#include <iostream>
#include <vector>
#include <thread>
#include <type_traits>
#include <regex>

#include "catch2/catch_all.hpp"
#include "crow.h"
#include "crow/middlewares/cookie_parser.h"
#include "crow/middlewares/cors.h"
#include "crow/middlewares/session.h"

using namespace std;
using namespace crow;
namespace fs = std::filesystem;

#ifdef CROW_USE_BOOST
namespace asio = boost::asio;
using asio_error_code = boost::system::error_code;
#else
using asio_error_code = asio::error_code;
#endif

#define LOCALHOST_ADDRESS "127.0.0.1"

/** simple http client class for making client requests */
class HttpClient
{
private:
    asio::io_context ic{};
    asio::ip::tcp::socket c;

public:
    /** construct an instance by address and port */
    HttpClient(std::string const& address, uint16_t port):
      c(ic)
    {
        c.connect(asio::ip::tcp::endpoint( asio::ip::make_address(address),
                                           port));
    }

    /** sends a request string through the socket */
    void send(const std::string& msg)
    {
        c.send(asio::buffer(msg));
    }

    /** sends a request string through the socket */
    void send(const char* const msg, size_t msg_size)
    {
        c.send(asio::buffer(msg, msg_size));
    }

    /** @returns the local TCP port the client is connected from */
    uint16_t local_port()
    {
        return c.local_endpoint().port();
    }


    /** method shall be called after sending a request with send
     * @returns the received response string */
    std::string receive()
    {
        char buf[2048];
        auto received = c.receive(asio::buffer(buf, sizeof(buf)));
        std::string rval(buf, received);
        return rval;
    }

    /** static method for making a request
     * @returns the received response string */
    static std::string request(const std::string& address,
                               uint16_t port,
                               const std::string& sendmsg)
    {
        HttpClient c(address, port);
        c.send(sendmsg);
        return c.receive();
    }
};

bool is_tcp_nodelay_enabled_for_connection_after_apply(const crow::detail::socket::tcp_socket_options& options)
{
    asio::io_context io_context;
    asio::ip::tcp::acceptor acceptor(io_context,
                                     asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 0));

    asio::ip::tcp::socket client_socket(io_context);
    client_socket.connect(acceptor.local_endpoint());

    asio::ip::tcp::socket server_socket(io_context);
    acceptor.accept(server_socket);

    crow::detail::socket::apply_tcp_socket_options(server_socket, options);

    asio::ip::tcp::no_delay no_delay;
    server_socket.get_option(no_delay);
    return no_delay.value();
}

// Collects the log lines that the server thread writes.
class LogCapture : public crow::ILogHandler
{
public:
    void log(const std::string& message, crow::LogLevel /*level*/) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lines_.push_back(message);
    }

    std::vector<std::string> lines()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return lines_;
    }

private:
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

size_t count_lines_containing(const std::vector<std::string>& lines, const std::string& text)
{
    return std::count_if(lines.begin(), lines.end(), [&](const std::string& line) {
        return line.find(text) != std::string::npos;
    });
}

TEST_CASE("Rule")
{
    TaggedRule<> r("/http/");
    r.name("abc");

    // empty handler - fail to validate
    try
    {
        r.validate();
        FAIL_CHECK("empty handler should fail to validate");
    }
    catch (runtime_error& /*e*/)
    {
    }

    int x = 0;

    // registering handler
    r([&x] {
        x = 1;
        return "";
    });

    r.validate();

    response res;
    request req;

    // executing handler
    CHECK(0 == x);
    r.handle(req, res, routing_params());
    CHECK(1 == x);

    // registering handler with request argument
    r([&x](const crow::request&) {
        x = 2;
        return "";
    });

    r.validate();

    // executing handler
    CHECK(1 == x);
    r.handle(req, res, routing_params());
    CHECK(2 == x);
} // Rule

TEST_CASE("QueryStringKeptOutOfUrlAcrossReads")
{
    // Minimal handler satisfying the HTTPParser Handler interface.
    struct Handler
    {
        void handle_url() {}
        void handle_header() {}
        void handle() {}
    };

    const std::string head = "GET /searchpath";
    const std::string tail = "?q=secret HTTP/1.1\r\nHost: x\r\n\r\n";

    // Baseline: the whole request in one feed() leaves req.url query-free.
    {
        Handler h;
        HTTPParser<Handler> parser(&h);
        const std::string whole = head + tail;
        CHECK(parser.feed(whole.data(), static_cast<int>(whole.size())));
        CHECK(parser.req.url == "/searchpath");
    }

    // The same bytes, split so the '?' arrives in a later read, must parse
    // identically. Before the fix req.url kept the whole "?q=secret".
    {
        Handler h;
        HTTPParser<Handler> parser(&h);
        CHECK(parser.feed(head.data(), static_cast<int>(head.size())));
        CHECK(parser.feed(tail.data(), static_cast<int>(tail.size())));
        CHECK(parser.req.url == "/searchpath");
        CHECK(parser.req.raw_url == "/searchpath?q=secret");
        const char* q = parser.req.url_params.get("q");
        CHECK((q != nullptr && std::string(q) == "secret"));
    }
} // QueryStringKeptOutOfUrlAcrossReads

TEST_CASE("EmptyRequestHeaderValueIsKept")
{
    // Minimal handler satisfying the HTTPParser Handler interface.
    struct Handler
    {
        void handle_url() {}
        void handle_header() {}
        void handle() {}
    };

    // An empty field value is legal, so the header has to reach req.headers like
    // any other. Before the fix it was dropped unless it happened to be the last
    // header of the block.
    {
        Handler h;
        HTTPParser<Handler> parser(&h);
        const std::string req = "GET / HTTP/1.1\r\nHost: x\r\nX-Empty:\r\nX-Next: 1\r\n\r\n";
        CHECK(parser.feed(req.data(), static_cast<int>(req.size())));
        CHECK(parser.req.headers.count("X-Empty") == 1u);
        CHECK(parser.req.get_header_value("X-Empty") == "");
        CHECK(parser.req.get_header_value("X-Next") == "1");
        CHECK(parser.req.get_header_value("Host") == "x");
    }

    // A value made only of optional whitespace is the same case.
    {
        Handler h;
        HTTPParser<Handler> parser(&h);
        const std::string req = "GET / HTTP/1.1\r\nHost: x\r\nX-Blank: \t \r\nX-Next: 1\r\n\r\n";
        CHECK(parser.feed(req.data(), static_cast<int>(req.size())));
        CHECK(parser.req.headers.count("X-Blank") == 1u);
        CHECK(parser.req.get_header_value("X-Blank") == "");
        CHECK(parser.req.get_header_value("X-Next") == "1");
    }

    // Consecutive empty values, with the headers around them keeping their own.
    {
        Handler h;
        HTTPParser<Handler> parser(&h);
        const std::string req = "GET / HTTP/1.1\r\nHost: x\r\nX-E1:\r\nX-E2:\r\nAuthorization: tok\r\n\r\n";
        CHECK(parser.feed(req.data(), static_cast<int>(req.size())));
        CHECK(parser.req.headers.count("X-E1") == 1u);
        CHECK(parser.req.headers.count("X-E2") == 1u);
        CHECK(parser.req.get_header_value("Authorization") == "tok");
    }

    // The count a duplicate-header check sees must not depend on which of the two
    // lines carries the empty value.
    {
        Handler h;
        HTTPParser<Handler> parser(&h);
        const std::string req = "GET / HTTP/1.1\r\nHost: x\r\nCookie:\r\nCookie: a=1\r\n\r\n";
        CHECK(parser.feed(req.data(), static_cast<int>(req.size())));
        CHECK(parser.req.headers.count("Cookie") == 2u);
    }
    {
        Handler h;
        HTTPParser<Handler> parser(&h);
        const std::string req = "GET / HTTP/1.1\r\nHost: x\r\nCookie: a=1\r\nCookie:\r\n\r\n";
        CHECK(parser.feed(req.data(), static_cast<int>(req.size())));
        CHECK(parser.req.headers.count("Cookie") == 2u);
    }
} // EmptyRequestHeaderValueIsKept

TEST_CASE("ParameterTagging")
{
    static_assert(black_magic::is_valid("<int><int><int>"), "valid url");
    static_assert(!black_magic::is_valid("<int><int<<int>"), "invalid url");
    static_assert(!black_magic::is_valid("nt>"), "invalid url");
    CHECK(1 == black_magic::get_parameter_tag("<int>"));
    CHECK(2 == black_magic::get_parameter_tag("<uint>"));
    CHECK(3 == black_magic::get_parameter_tag("<float>"));
    CHECK(3 == black_magic::get_parameter_tag("<double>"));
    CHECK(4 == black_magic::get_parameter_tag("<str>"));
    CHECK(4 == black_magic::get_parameter_tag("<string>"));
    CHECK(5 == black_magic::get_parameter_tag("<path>"));
    CHECK(6 * 6 + 6 + 1 == black_magic::get_parameter_tag("<int><int><int>"));
    CHECK(6 * 6 + 6 + 2 == black_magic::get_parameter_tag("<uint><int><int>"));
    CHECK(6 * 6 + 6 * 3 + 2 ==
          black_magic::get_parameter_tag("<uint><double><int>"));

    // url definition parsed in compile time, build into *one number*, and given
    // to template argument
    static_assert(
      std::is_same<black_magic::S<uint64_t, double, int64_t>,
                   black_magic::arguments<6 * 6 + 6 * 3 + 2>::type>::value,
      "tag to type container");
} // ParameterTagging

TEST_CASE("PathRouting")
{
    SimpleApp app;

    CROW_ROUTE(app, "/file")
    ([] {
        return "file";
    });

    CROW_ROUTE(app, "/path/")
    ([] {
        return "path";
    });

    app.validate();

    {
        request req;
        response res;

        req.url = "/file";

        app.handle_full(req, res);

        CHECK(200 == res.code);
    }
    {
        request req;
        response res;

        req.url = "/file/";

        app.handle_full(req, res);
        CHECK(404 == res.code);
    }
    {
        request req;
        response res;

        req.url = "/path";

        app.handle_full(req, res);
        CHECK(404 != res.code);
    }
    {
        request req;
        response res;

        req.url = "/path/";

        app.handle_full(req, res);
        CHECK(200 == res.code);
    }
} // PathRouting

TEST_CASE("InvalidPathRouting")
{
    SimpleApp app;

    CROW_ROUTE(app, "invalid_route")
    ([] {
        return "should not arrive here";
    });

    try
    {
        app.validate();
        FAIL_CHECK();
    }
    catch (std::exception& e)
    {
        auto expected_exception_text = "Internal error: Routes must start with a '/'";
        CHECK(strcmp(expected_exception_text, e.what()) == 0);
    }
} // InvalidPathRouting

TEST_CASE("RoutingTest")
{
    SimpleApp app;
    int A{};
    uint32_t B{};
    double C{};
    string D{};
    string E{};

    CROW_ROUTE(app, "/0/<uint>")
    ([&](uint32_t b) {
        B = b;
        return "OK";
    });

    CROW_ROUTE(app, "/1/<int>/<uint>")
    ([&](int a, uint32_t b) {
        A = a;
        B = b;
        return "OK";
    });

    CROW_ROUTE(app, "/4/<int>/<uint>/<double>/<string>")
    ([&](int a, uint32_t b, double c, string d) {
        A = a;
        B = b;
        C = c;
        D = d;
        return "OK";
    });

    CROW_ROUTE(app, "/5/<int>/<uint>/<double>/<string>/<path>")
    ([&](int a, uint32_t b, double c, string d, string e) {
        A = a;
        B = b;
        C = c;
        D = d;
        E = e;
        return "OK";
    });

    app.validate();
    // app.debug_print();
    {
        request req;
        response res;

        req.url = "/-1";

        app.handle_full(req, res);

        CHECK(404 == res.code);
    }

    {
        request req;
        response res;

        req.url = "/0/1001999";

        app.handle_full(req, res);

        CHECK(200 == res.code);

        CHECK(1001999 == B);
    }

    {
        request req;
        response res;

        req.url = "/1/-100/1999";

        app.handle_full(req, res);

        CHECK(200 == res.code);

        CHECK(-100 == A);
        CHECK(1999 == B);
    }
    {
        request req;
        response res;

        req.url = "/4/5000/3/-2.71828/hellhere";
        req.add_header("TestHeader", "Value");

        app.handle_full(req, res);

        CHECK(200 == res.code);

        CHECK(5000 == A);
        CHECK(3 == B);
        REQUIRE_THAT(-2.71828, Catch::Matchers::WithinAbs(C, 1e-9));
        CHECK("hellhere" == D);
    }
    {
        request req;
        response res;

        req.url = "/5/-5/999/3.141592/hello_there/a/b/c/d";
        req.add_header("TestHeader", "Value");

        app.handle_full(req, res);

        CHECK(200 == res.code);

        CHECK(-5 == A);
        CHECK(999 == B);
        REQUIRE_THAT(3.141592, Catch::Matchers::WithinAbs(C, 1e-9));
        CHECK("hello_there" == D);
        CHECK("a/b/c/d" == E);
    }
} // RoutingTest

TEST_CASE("routing_params")
{
    routing_params rp;
    rp.int_params.push_back(1);
    rp.int_params.push_back(5);
    rp.uint_params.push_back(2);
    rp.double_params.push_back(3);
    rp.string_params.push_back("hello");
    CHECK(1 == rp.get<int64_t>(0));
    CHECK(5 == rp.get<int64_t>(1));
    CHECK(2 == rp.get<uint64_t>(0));
    REQUIRE_THAT(3, Catch::Matchers::WithinAbs(rp.get<double>(0), 1e-9));
    CHECK("hello" == rp.get<string>(0));
} // routing_params

TEST_CASE("handler_with_response")
{
    SimpleApp app;
    CROW_ROUTE(app, "/")
    ([](const crow::request&, crow::response&) {});
} // handler_with_response

TEST_CASE("http_method")
{
    SimpleApp app;

    CROW_ROUTE(app, "/").methods("POST"_method,
                                 "GET"_method)([](const request& req) {
        if (req.method == "GET"_method)
            return "2";
        else
            return "1";
    });

    CROW_ROUTE(app, "/head_only")
      .methods("HEAD"_method)([](const request& /*req*/) {
          return response{202};
      });
    CROW_ROUTE(app, "/get_only")
      .methods("GET"_method)([](const request& /*req*/) {
          return "get";
      });
    CROW_ROUTE(app, "/post_only")
      .methods("POST"_method)([](const request& /*req*/) {
          return "post";
      });
    CROW_ROUTE(app, "/patch_only")
      .methods("PATCH"_method)([](const request& /*req*/) {
          return "patch";
      });
    CROW_ROUTE(app, "/purge_only")
      .methods("PURGE"_method)([](const request& /*req*/) {
          return "purge";
      });

    app.validate();
    app.debug_print();

    // cannot have multiple handlers for the same url
    // CROW_ROUTE(app, "/")
    //.methods("GET"_method)
    //([]{ return "2"; });

    {
        request req;
        response res;

        req.url = "/";
        app.handle_full(req, res);

        CHECK("2" == res.body);
    }
    {
        request req;
        response res;

        req.url = "/";
        req.method = "POST"_method;
        app.handle_full(req, res);

        CHECK("1" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/head_only";
        req.method = "HEAD"_method;
        app.handle_full(req, res);

        CHECK(202 == res.code);
        CHECK("" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/get_only";
        app.handle_full(req, res);

        CHECK("get" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/patch_only";
        req.method = "PATCH"_method;
        app.handle_full(req, res);

        CHECK("patch" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/purge_only";
        req.method = "PURGE"_method;
        app.handle_full(req, res);

        CHECK("purge" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/get_only";
        req.method = "POST"_method;
        app.handle_full(req, res);

        CHECK("get" != res.body);
    }

    {
        request req;
        response res;

        req.url = "/get_only";
        req.method = "POST"_method;
        app.handle_full(req, res);

        CHECK(405 == res.code);
    }

    {
        request req;
        response res;

        req.url = "/get_only";
        req.method = "HEAD"_method;
        app.handle_full(req, res);

        CHECK(200 == res.code);
        CHECK("" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/";
        req.method = "OPTIONS"_method;
        app.handle_full(req, res);

#ifdef CROW_RETURNS_OK_ON_HTTP_OPTIONS_REQUEST
        CHECK(200 == res.code);
#else
        CHECK(204 == res.code);
#endif
        CHECK("OPTIONS, HEAD, GET, POST" == res.get_header_value("Allow"));
    }

    {
        request req;
        response res;

        req.url = "/does_not_exist";
        req.method = "OPTIONS"_method;
        app.handle_full(req, res);

        CHECK(404 == res.code);
    }

    {
        request req;
        response res;

        req.url = "/*";
        req.method = "OPTIONS"_method;
        app.handle_full(req, res);

#ifdef CROW_RETURNS_OK_ON_HTTP_OPTIONS_REQUEST
        CHECK(200 == res.code);
#else
        CHECK(204 == res.code);
#endif
        CHECK("OPTIONS, HEAD, GET, POST, PATCH, PURGE" == res.get_header_value("Allow"));
    }

    {
        request req;
        response res;

        req.url = "/head_only";
        req.method = "OPTIONS"_method;
        app.handle_full(req, res);

#ifdef CROW_RETURNS_OK_ON_HTTP_OPTIONS_REQUEST
        CHECK(200 == res.code);
#else
        CHECK(204 == res.code);
#endif
        CHECK("OPTIONS, HEAD" == res.get_header_value("Allow"));
    }
} // http_method

TEST_CASE("validate can be called multiple times")
{
    SimpleApp app;
    CROW_ROUTE(app, "/")
    ([]() {
        return "1";
    });
    app.validate();
    app.validate();

    CROW_ROUTE(app, "/test")
    ([]() {
        return "1";
    });
    app.validate();

    try
    {
        CROW_ROUTE(app, "/")
        ([]() {
            return "1";
        });
        app.validate();
        FAIL_CHECK();
    }
    catch (std::exception& e)
    {
        CROW_LOG_DEBUG << e.what();
    }
} // validate can be called multiple times

TEST_CASE("server_handling_error_request")
{
    SimpleApp app;
    CROW_ROUTE(app, "/")
    ([] {
        return "A";
    });
    // Server<SimpleApp> server(&app, LOCALHOST_ADDRESS, 45451);
    // auto _ = async(launch::async, [&]{server.run();});
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    try
    {
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451, "POX");
        FAIL_CHECK();
    }
    catch (std::exception& e)
    {
        CROW_LOG_DEBUG << e.what();
    }
    app.stop();
} // server_handling_error_request

TEST_CASE("server_invalid_ip_address")
{
    SimpleApp app;
    CROW_ROUTE(app, "/")
    ([] {
        return "A";
    });
    auto _ = app.bindaddr("192.").port(45451).run_async();
    auto state = app.wait_for_server_start();

    // we should run into a timeout as the server will not started
    CHECK(state==cv_status::timeout);
} // server_invalid_ip_address

TEST_CASE("server_port_in_use")
{
    // Hold a loopback port without SO_REUSEADDR, which would let Windows bind Crow to it too.
    asio::io_context ic;
    asio::ip::tcp::acceptor holder(ic);
    holder.open(asio::ip::tcp::v4());
    holder.bind(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 0));
    holder.listen();
    const uint16_t port = holder.local_endpoint().port();

    // Other tests change the global log level, and the error lines must reach the capture.
    const crow::LogLevel saved_level = crow::logger::get_current_log_level();
    crow::logger::setLogLevel(crow::LogLevel::Error);
    LogCapture capture;
    crow::logger::setHandler(&capture);

    SimpleApp app;
    CROW_ROUTE(app, "/")
    ([] {
        return "A";
    });
    auto server = app.bindaddr(LOCALHOST_ADDRESS).port(port).run_async();
    // A bind that unexpectedly succeeds would make run() block forever.
    if (server.wait_for(chrono::seconds(10)) != future_status::ready)
        app.stop();
    CHECK_NOTHROW(server.get());

    // The logger has no getter for its handler, so the default output is restored with one that outlives the test.
    static crow::CerrLogHandler cerr_handler;
    crow::logger::setHandler(&cerr_handler);
    crow::logger::setLogLevel(saved_level);

    CHECK_FALSE(app.is_bound());
    const std::string expected = "Failed to bind to " LOCALHOST_ADDRESS ":" + std::to_string(port) + " - ";
    const auto lines = capture.lines();
    const auto line = std::find_if(lines.begin(), lines.end(), [](const std::string& l) {
        return l.rfind("Failed to bind to ", 0) == 0;
    });
    REQUIRE(line != lines.end());
    CHECK_THAT(*line, Catch::Matchers::StartsWith(expected));
    // The bind error follows the endpoint.
    CHECK(line->size() > expected.size());
} // server_port_in_use


TEST_CASE("server_dynamic_port_allocation")
{
    SimpleApp app;
    CROW_ROUTE(app, "/")
    ([] {
        return "A";
    });
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    asio::io_context ic;
    {
        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));
    }
    app.stop();
} // server_dynamic_port_allocation

TEST_CASE("server_handling_error_request_http_version")
{
    SimpleApp app;
    CROW_ROUTE(app, "/")
    ([] {
        return "A";
    });
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    {
        try
        {
            auto resp = HttpClient::request(LOCALHOST_ADDRESS,
                                                   45451,
                                                   "POST /\r\nContent-Length:3\r\nX-HeaderTest: 123\r\n\r\nA=B\r\n");
            FAIL_CHECK();
        }
        catch (std::exception& e)
        {
            CROW_LOG_DEBUG << e.what();
        }
    }
    app.stop();
} // server_handling_error_request_http_version

TEST_CASE("multi_server")
{
    SimpleApp app1, app2;
    CROW_ROUTE(app1, "/").methods("GET"_method,
                                  "POST"_method)([] {
        return "A";
    });
    CROW_ROUTE(app2, "/").methods("GET"_method,
                                  "POST"_method)([] {
        return "B";
    });

    auto _ = app1.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    auto _2 = app2.bindaddr(LOCALHOST_ADDRESS).port(45452).run_async();
    app1.wait_for_server_start();
    app2.wait_for_server_start();

    std::string sendmsg =
      "POST / HTTP/1.0\r\nContent-Length:3\r\nX-HeaderTest: 123\r\n\r\nA=B\r\n";
    {
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                        "POST / HTTP/1.0\r\nContent-Length:3\r\nX-HeaderTest: 123\r\n\r\nA=B\r\n");
        CHECK('A' == resp.at(resp.length() - 1));
    }

    {
        HttpClient c(LOCALHOST_ADDRESS, 45452);
        for (auto ch : sendmsg)
        {
            char buff[1] = {ch};
            c.send(buff, 1);
        }

        auto resp = c.receive();
        CHECK('B' == resp.at(resp.length() - 1));
    }

    app1.stop();
    app2.stop();
} // multi_server


TEST_CASE("undefined_status_code")
{
    SimpleApp app;
    CROW_ROUTE(app, "/get123")
    ([] {
        //this status does not exist statusCodes map defined in include/crow/http_connection.h
        const int undefinedStatusCode = 123;
        return response(undefinedStatusCode, "this should return 500");
    });

    CROW_ROUTE(app, "/get200")
    ([] {
        return response(200, "ok");
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45471).run_async();
    app.wait_for_server_start();

    asio::io_context ic;
    auto sendRequestAndGetStatusCode = [&](const std::string& route) -> unsigned {
        asio::ip::tcp::socket socket(ic);
        socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));

        asio::streambuf request;
        std::ostream request_stream(&request);
        request_stream << "GET " << route << " HTTP/1.0\r\n";
        request_stream << "Host: " << LOCALHOST_ADDRESS << "\r\n";
        request_stream << "Accept: */*\r\n";
        request_stream << "Connection: close\r\n\r\n";

        // Send the request.
        asio::write(socket, request);

        asio::streambuf response;
        asio::read_until(socket, response, "\r\n");

        std::istream response_stream(&response);
        std::string http_version;
        response_stream >> http_version;
        unsigned status_code = 0;
        response_stream >> status_code;

        return status_code;
    };

    unsigned statusCode = sendRequestAndGetStatusCode("/get200");
    CHECK(statusCode == 200);

    statusCode = sendRequestAndGetStatusCode("/get123");
    CHECK(statusCode == 500);

    app.stop();
} // undefined_status_code

TEST_CASE("black_magic")
{
    using namespace black_magic;
    static_assert(
      std::is_same<void, last_element_type<int, char, void>::type>::value,
      "last_element_type");
    static_assert(std::is_same<char, pop_back<int, char, void>::rebind<
                                       last_element_type>::type>::value,
                  "pop_back");
    static_assert(
      std::is_same<int, pop_back<int, char, void>::rebind<pop_back>::rebind<
                          last_element_type>::type>::value,
      "pop_back");
} // black_magic

struct NullMiddleware
{
    struct context
    {};

    template<typename AllContext>
    void before_handle(request&, response&, context&, AllContext&)
    {}

    template<typename AllContext>
    void after_handle(request&, response&, context&, AllContext&)
    {}
};

struct NullSimpleMiddleware
{
    struct context
    {};

    void before_handle(request& /*req*/, response& /*res*/, context& /*ctx*/) {}

    void after_handle(request& /*req*/, response& /*res*/, context& /*ctx*/) {}
};

TEST_CASE("middleware_simple")
{
    App<NullMiddleware, NullSimpleMiddleware> app;
    TCPAcceptor::endpoint endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 45451);
    decltype(app)::server_t server(&app, endpoint);

    CROW_ROUTE(app, "/")
    ([&](const crow::request& req) {
        app.get_context<NullMiddleware>(req);
        app.get_context<NullSimpleMiddleware>(req);
        return "";
    });
}

struct IntSettingMiddleware
{
    struct context
    {
        int val;
    };

    template<typename AllContext>
    void before_handle(request&, response&, context& ctx, AllContext&)
    {
        ctx.val = 1;
    }

    template<typename AllContext>
    void after_handle(request&, response&, context& ctx, AllContext&)
    {
        ctx.val = 2;
    }
};

std::vector<std::string> test_middleware_context_vector;

struct empty_type
{};

template<bool Local>
struct FirstMW : public std::conditional<Local, crow::ILocalMiddleware, empty_type>::type
{
    struct context
    {
        std::vector<string> v;
    };

    void before_handle(request& /*req*/, response& /*res*/, context& ctx)
    {
        ctx.v.push_back("1 before");
    }

    void after_handle(request& /*req*/, response& /*res*/, context& ctx)
    {
        ctx.v.push_back("1 after");
        test_middleware_context_vector = ctx.v;
    }
};

template<bool Local>
struct SecondMW : public std::conditional<Local, crow::ILocalMiddleware, empty_type>::type
{
    struct context
    {};
    template<typename AllContext>
    void before_handle(request& req, response& res, context&, AllContext& all_ctx)
    {
        all_ctx.template get<FirstMW<Local>>().v.push_back("2 before");
        if (req.url.find("/break") != std::string::npos) res.end();
    }

    template<typename AllContext>
    void after_handle(request&, response&, context&, AllContext& all_ctx)
    {
        all_ctx.template get<FirstMW<Local>>().v.push_back("2 after");
    }
};

template<bool Local>
struct ThirdMW : public std::conditional<Local, crow::ILocalMiddleware, empty_type>::type
{
    struct context
    {};
    template<typename AllContext>
    void before_handle(request&, response&, context&, AllContext& all_ctx)
    {
        all_ctx.template get<FirstMW<Local>>().v.push_back("3 before");
    }

    template<typename AllContext>
    void after_handle(request&, response&, context&, AllContext& all_ctx)
    {
        all_ctx.template get<FirstMW<Local>>().v.push_back("3 after");
    }
};

TEST_CASE("middleware_context")
{
    // SecondMW depends on FirstMW (it uses all_ctx.get<FirstMW>)
    // so it leads to compile error if we remove FirstMW from definition
    // App<IntSettingMiddleware, SecondMW> app;
    // or change the order of FirstMW and SecondMW
    // App<IntSettingMiddleware, SecondMW, FirstMW> app;

    App<IntSettingMiddleware, FirstMW<false>, SecondMW<false>, ThirdMW<false>> app;

    int x{};
    CROW_ROUTE(app, "/")
    ([&](const request& req) {
        {
            auto& ctx = app.get_context<IntSettingMiddleware>(req);
            x = ctx.val;
        }
        {
            auto& ctx = app.get_context<FirstMW<false>>(req);
            ctx.v.push_back("handle");
        }

        return "";
    });
    CROW_ROUTE(app, "/break")
    ([&](const request& req) {
        {
            auto& ctx = app.get_context<FirstMW<false>>(req);
            ctx.v.push_back("handle");
        }

        return "";
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    {
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                        "GET /\r\n\r\n");
    }
    {
        auto& out = test_middleware_context_vector;
        CHECK(1 == x);
        bool cond = 7 == out.size();
        CHECK(cond);
        if (cond)
        {
            CHECK("1 before" == out[0]);
            CHECK("2 before" == out[1]);
            CHECK("3 before" == out[2]);
            CHECK("handle" == out[3]);
            CHECK("3 after" == out[4]);
            CHECK("2 after" == out[5]);
            CHECK("1 after" == out[6]);
        }
    }
    std::string sendmsg2 = "GET /break\r\n\r\n";
    {
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                        sendmsg2);
    }
    {
        auto& out = test_middleware_context_vector;
        bool cond = 4 == out.size();
        CHECK(cond);
        if (cond)
        {
            CHECK("1 before" == out[0]);
            CHECK("2 before" == out[1]);
            CHECK("2 after" == out[2]);
            CHECK("1 after" == out[3]);
        }
    }
    app.stop();
} // middleware_context

struct LocalSecretMiddleware : crow::ILocalMiddleware
{
    struct context
    {};

    void before_handle(request& /*req*/, response& res, context& /*ctx*/)
    {
        res.code = 403;
        res.end();
    }

    void after_handle(request& /*req*/, response& /*res*/, context& /*ctx*/)
    {}
};

TEST_CASE("local_middleware")
{

    App<LocalSecretMiddleware> app;

    CROW_ROUTE(app, "/")
    ([]() {
        return "works!";
    });

    CROW_ROUTE(app, "/secret")
      .middlewares<decltype(app), LocalSecretMiddleware>()([]() {
          return "works!";
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    {
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                        "GET /\r\n\r\n");

        CHECK(resp.find("200") != std::string::npos);
    }

    {
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                        "GET /secret\r\n\r\n");

        CHECK(resp.find("403") != std::string::npos);
    }

    app.stop();
} // local_middleware

struct OnlyMoveConstructor
{
    OnlyMoveConstructor(int) {}
    OnlyMoveConstructor(const OnlyMoveConstructor&) = delete;
    OnlyMoveConstructor(OnlyMoveConstructor&&) = default;
};

TEST_CASE("app_constructor")
{
    App<NullMiddleware, OnlyMoveConstructor, FirstMW<false>, SecondMW<false>>
      app1(OnlyMoveConstructor(1), SecondMW<false>{});
    App<NullMiddleware, OnlyMoveConstructor, FirstMW<false>, SecondMW<false>>
      app2(FirstMW<false>{}, OnlyMoveConstructor(1));
} // app_constructor

TEST_CASE("middleware_blueprint")
{
    // Same logic as middleware_context, but middleware is added with blueprints
    App<FirstMW<true>, SecondMW<true>, ThirdMW<true>> app;

    Blueprint bp1("a", "c1", "c1");
    bp1.CROW_MIDDLEWARES(app, FirstMW<true>);

    Blueprint bp2("b", "c2", "c2");
    bp2.CROW_MIDDLEWARES(app, SecondMW<true>);

    Blueprint bp3("c", "c3", "c3");

    CROW_BP_ROUTE(bp2, "/")
      .CROW_MIDDLEWARES(app, ThirdMW<true>)([&app](const crow::request& req) {
          {
              auto& ctx = app.get_context<FirstMW<true>>(req);
              ctx.v.push_back("handle");
          }
          return "";
      });

    CROW_BP_ROUTE(bp3, "/break")
      .CROW_MIDDLEWARES(app, SecondMW<true>, ThirdMW<true>)([&app](const crow::request& req) {
          {
              auto& ctx = app.get_context<FirstMW<true>>(req);
              ctx.v.push_back("handle");
          }
          return "";
      });

    bp1.register_blueprint(bp3);
    bp1.register_blueprint(bp2);
    app.register_blueprint(bp1);

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    {
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                        "GET /a/b/\r\n\r\n");
    }
    {
        auto& out = test_middleware_context_vector;
        bool cond = 7 == out.size();
        CHECK(cond);
        if (cond)
        {
            CHECK("1 before" == out[0]);
            CHECK("2 before" == out[1]);
            CHECK("3 before" == out[2]);
            CHECK("handle" == out[3]);
            CHECK("3 after" == out[4]);
            CHECK("2 after" == out[5]);
            CHECK("1 after" == out[6]);
        }
    }
    {
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                        "GET /a/c/break\r\n\r\n");
    }
    {
        auto& out = test_middleware_context_vector;
        bool cond = 4 == out.size();
        CHECK(cond);
        if (cond)
        {
            CHECK("1 before" == out[0]);
            CHECK("2 before" == out[1]);
            CHECK("2 after" == out[2]);
            CHECK("1 after" == out[3]);
        }
    }

    app.stop();
} // middleware_blueprint


TEST_CASE("middleware_cookieparser_parse")
{
    App<CookieParser> app;

    std::string value1;
    std::string value2;
    std::string value3;
    std::string value4;

    CROW_ROUTE(app, "/")
    ([&](const request& req) {
        {
            auto& ctx = app.get_context<CookieParser>(req);
            value1 = ctx.get_cookie("key1");
            value2 = ctx.get_cookie("key2");
            value3 = ctx.get_cookie("key3");
            value4 = ctx.get_cookie("key4");
        }

        return "";
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                    "GET /\r\nCookie: key1=value1; key2=\"val=ue2\"; key3=\"val\"ue3\"; "
                                    "key4=\"val\"ue4\"\r\n\r\n");
    CHECK("value1" == value1);
    CHECK("val=ue2" == value2);
    CHECK("val\"ue3" == value3);
    CHECK("val\"ue4" == value4);
    app.stop();
} // middleware_cookieparser_parse


TEST_CASE("middleware_cookieparser_format")
{
    using Cookie = CookieParser::Cookie;

    auto valid = [](const std::string& s, int parts) {
        return std::count(s.begin(), s.end(), ';') == parts - 1;
    };

    // basic
    {
        auto c = Cookie("key", "value");
        auto s = c.dump();
        CHECK(valid(s, 1));
        CHECK(s == "key=value");
    }
    // max-age + domain
    {
        auto c = Cookie("key", "value")
                   .max_age(123)
                   .domain("example.com");
        auto s = c.dump();
        CHECK(valid(s, 3));
        CHECK(s.find("key=value") != std::string::npos);
        CHECK(s.find("Max-Age=123") != std::string::npos);
        CHECK(s.find("Domain=example.com") != std::string::npos);
    }
    // samesite + secure
    {
        auto c = Cookie("key", "value")
                   .secure()
                   .same_site(Cookie::SameSitePolicy::None);
        auto s = c.dump();
        CHECK(valid(s, 3));
        CHECK(s.find("Secure") != std::string::npos);
        CHECK(s.find("SameSite=None") != std::string::npos);
    }
    // expires
    {
        std::time_t tp;
        std::time(&tp);
        std::tm* tm = std::gmtime(&tp);
        std::istringstream ss("2000-11-01 23:59:59");
        ss >> std::get_time(tm, "%Y-%m-%d %H:%M:%S");
        std::mktime(tm);

        auto c = Cookie("key", "value")
                   .expires(*tm);
        auto s = c.dump();
        CHECK(valid(s, 2));
        CHECK(s.find("Expires=Wed, 01 Nov 2000 23:59:59 GMT") != std::string::npos);
    }
    // prototype
    {
        auto c = Cookie("key");
        c.value("value");
        auto s = c.dump();
        CHECK(valid(s, 1));
        CHECK(s == "key=value");
    }
} // middleware_cookieparser_format

TEST_CASE("middleware_cors")
{
    App<crow::CORSHandler> app;

    auto& cors = app.get_middleware<crow::CORSHandler>();
    // clang-format off
    cors
      .prefix("/origin")
        .origin("test.test")
      .prefix("/auth-origin")
        .allow_credentials()
      .prefix("/expose")
        .expose("exposed-header")
      .prefix("/nocors")
        .ignore();
    // clang-format on

    Blueprint bp_origin("bp-origin");
    Blueprint bp_nocors("bp-nocors");
    cors.blueprint(bp_origin).origin("bp.test");
    cors.blueprint(bp_nocors).ignore();

    CROW_BP_ROUTE(bp_origin, "/path")
    ([&](const request&) {
        return "-";
    });

    CROW_BP_ROUTE(bp_nocors, "/path")
    ([&](const request&) {
        return "-";
    });

    app.register_blueprint(bp_origin);
    app.register_blueprint(bp_nocors);

    CROW_ROUTE(app, "/")
    ([&](const request&) {
        return "-";
    });

    CROW_ROUTE(app, "/origin")
    ([&](const request&) {
        return "-";
    });

    CROW_ROUTE(app, "/auth-origin")
    ([&](const request&) {
        return "-";
    });

    CROW_ROUTE(app, "/auth-origin").methods(crow::HTTPMethod::Post)([&](const request&) {
        return "-";
    });

    CROW_ROUTE(app, "/expose")
    ([&](const request&) {
        return "-";
    });

    CROW_ROUTE(app, "/nocors/path")
    ([&](const request&) {
        return "-";
    });

    const auto port = 33333;
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(port).run_async();
    app.wait_for_server_start();

    // the response may arrive in several segments, so read the whole header block
    auto request_headers = [&](const std::string& msg) {
        HttpClient c(LOCALHOST_ADDRESS, port);
        c.send(msg);
        std::string headers;
        while (headers.find("\r\n\r\n") == std::string::npos)
            headers += c.receive();
        return headers;
    };

    auto resp = HttpClient::request(LOCALHOST_ADDRESS, port,
                                    "OPTIONS / HTTP/1.1\r\n\r\n");

    CHECK(resp.find("Access-Control-Allow-Origin: *") != std::string::npos);

    resp = request_headers("GET /\r\n\r\n");
    CHECK(resp.find("Access-Control-Allow-Origin: *") != std::string::npos);
    CHECK(resp.find("Vary: Origin") == std::string::npos);

    resp = request_headers("GET /origin\r\n\r\n");
    CHECK(resp.find("Access-Control-Allow-Origin: test.test") != std::string::npos);
    CHECK(resp.find("Vary: Origin") == std::string::npos);

    resp = request_headers("GET /auth-origin\r\nOrigin: test-client\r\n\r\n");
    CHECK(resp.find("Access-Control-Allow-Origin: test-client") != std::string::npos);
    CHECK(resp.find("Access-Control-Allow-Credentials: true") != std::string::npos);
    CHECK(resp.find("Vary: Origin") != std::string::npos);

    // the reflected origin depends on the request, even when no Origin was sent
    resp = request_headers("GET /auth-origin\r\n\r\n");
    CHECK(resp.find("Access-Control-Allow-Origin:") == std::string::npos);
    CHECK(resp.find("Vary: Origin") != std::string::npos);

    resp = HttpClient::request(LOCALHOST_ADDRESS, port,
                               "OPTIONS /auth-origin HTTP/1.1\r\n\r\n");
    CHECK(resp.find("Access-Control-Allow-Origin: *") != std::string::npos);
    CHECK(resp.find("Access-Control-Allow-Credentials: true") == std::string::npos);

    resp = HttpClient::request(LOCALHOST_ADDRESS, port,
                               "GET /expose\r\n\r\n");
    CHECK(resp.find("Access-Control-Expose-Headers: exposed-header") != std::string::npos);

    resp = HttpClient::request(LOCALHOST_ADDRESS, port,
                               "GET /nocors/path\r\n\r\n");

    CHECK(resp.find("Access-Control-Allow-Origin:") == std::string::npos);

    resp = request_headers("GET /bp-origin/path\r\n\r\n");
    CHECK(resp.find("Access-Control-Allow-Origin: bp.test") != std::string::npos);

    resp = request_headers("GET /bp-nocors/path\r\n\r\n");
    CHECK(resp.find("Access-Control-Allow-Origin:") == std::string::npos);

    app.stop();
} // middleware_cors

TEST_CASE("middleware_session")
{
    static char buf[5012];

    using Session = SessionMiddleware<InMemoryStore>;

    App<crow::CookieParser, Session> app{
      Session{InMemoryStore{}}};

    CROW_ROUTE(app, "/get")
    ([&](const request& req) {
        auto& session = app.get_context<Session>(req);
        auto key = req.url_params.get("key");
        return session.string(key);
    });

    CROW_ROUTE(app, "/set")
    ([&](const request& req) {
        auto& session = app.get_context<Session>(req);
        auto key = req.url_params.get("key");
        auto value = req.url_params.get("value");
        session.set(key, value);
        return "ok";
    });

    CROW_ROUTE(app, "/count")
    ([&](const request& req) {
        auto& session = app.get_context<Session>(req);
        session.apply("counter", [](int v) {
            return v + 2;
        });
        return session.string("counter");
    });

    CROW_ROUTE(app, "/lock")
    ([&](const request& req) {
        auto& session = app.get_context<Session>(req);
        session.mutex().lock();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        session.mutex().unlock();
        return "OK";
    });

    CROW_ROUTE(app, "/check_lock")
    ([&](const request& req) {
        auto& session = app.get_context<Session>(req);
        if (session.mutex().try_lock())
            return "LOCKED";
        else
        {
            session.mutex().unlock();
            return "FAILED";
        };
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();

    app.wait_for_server_start();
    asio::io_context ic;

    auto make_request = [&](const std::string& rq) {
        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
        c.send(asio::buffer(rq));
        c.receive(asio::buffer(buf, 2048));
        c.close();
        return std::string(buf);
    };

    std::string cookie = "Cookie: session=";

    // test = works
    {
        auto res = make_request(
          "GET /set?key=test&value=works\r\n" + cookie + "\r\n\r\n");

        const std::regex cookiev_regex("Cookie:\\ssession=(.*?);", std::regex::icase);
        auto istart = std::sregex_token_iterator(res.begin(), res.end(), cookiev_regex, 1);
        auto iend = std::sregex_token_iterator();

        CHECK(istart != iend);
        cookie.append(istart->str());
        cookie.push_back(';');

        // the session id is an authentication token, so the default cookie must
        // not be reachable from document.cookie and should not ride cross-site requests
        CHECK(res.find("HttpOnly") != std::string::npos);
        CHECK(res.find("SameSite=Lax") != std::string::npos);
    }

    // check test = works
    {
        auto res = make_request("GET /get?key=test\r\n" + cookie + "\r\n\r\n");
        CHECK(res.find("works") != std::string::npos);
    }

    // check counter
    {
        for (int i = 1; i < 5; i++)
        {
            auto res = make_request("GET /count\r\n" + cookie + "\r\n\r\n");
            CHECK(res.find(std::to_string(2 * i)) != std::string::npos);
        }
    }

    // lock
    {
        asio::ip::tcp::socket c_lock(ic);
        c_lock.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
        c_lock.send(asio::buffer("GET /lock\r\n" + cookie + "\r\n\r\n"));

        auto res = make_request("GET /check_lock\r\n" + cookie + "\r\n\r\n");
        CHECK(res.find("LOCKED") != std::string::npos);

        c_lock.close();
    }


    app.stop();
} // middleware_session

TEST_CASE("session_contains_locks_session")
{
    static char buf[5012];

    using Session = SessionMiddleware<InMemoryStore>;

    App<crow::CookieParser, Session> app{
      Session{InMemoryStore{}}};

    std::atomic<bool> holding{false};
    std::atomic<bool> contains_returned{false};
    std::atomic<bool> contains_returned_while_held{false};

    CROW_ROUTE(app, "/set")
    ([&](const request& req) {
        auto& session = app.get_context<Session>(req);
        session.set("key", "value");
        return "ok";
    });

    // holds the session lock, then waits for the concurrent /contains request
    CROW_ROUTE(app, "/hold")
    ([&](const request& req) {
        auto& session = app.get_context<Session>(req);
        session.mutex().lock();
        holding = true;
        for (int i = 0; i < 200 && !contains_returned; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        contains_returned_while_held = contains_returned.load();
        session.mutex().unlock();
        return "held";
    });

    CROW_ROUTE(app, "/contains")
    ([&](const request& req) {
        auto& session = app.get_context<Session>(req);
        session.contains("key");
        contains_returned = true;
        return "checked";
    });

    auto _ = app.concurrency(4).bindaddr(LOCALHOST_ADDRESS).port(45453).run_async();

    app.wait_for_server_start();
    asio::io_context ic;

    auto connect = [&](asio::ip::tcp::socket& c) {
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), 45453));
    };

    std::string cookie = "Cookie: session=";

    // create the session and keep its id, so that both requests below share
    // the same CachedSession
    {
        asio::ip::tcp::socket c(ic);
        connect(c);
        c.send(asio::buffer("GET /set\r\n" + cookie + "\r\n\r\n"));
        c.receive(asio::buffer(buf, 2048));
        c.close();
        std::string res(buf);

        const std::regex cookiev_regex("Cookie:\\ssession=(.*?);", std::regex::icase);
        auto istart = std::sregex_token_iterator(res.begin(), res.end(), cookiev_regex, 1);
        auto iend = std::sregex_token_iterator();
        REQUIRE(istart != iend);
        cookie.append(istart->str());
        cookie.push_back(';');
    }

    {
        asio::ip::tcp::socket c_hold(ic);
        connect(c_hold);
        c_hold.send(asio::buffer("GET /hold\r\n" + cookie + "\r\n\r\n"));

        while (!holding)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));

        asio::ip::tcp::socket c_contains(ic);
        connect(c_contains);
        c_contains.send(asio::buffer("GET /contains\r\n" + cookie + "\r\n\r\n"));
        c_contains.receive(asio::buffer(buf, 2048));
        c_contains.close();

        c_hold.receive(asio::buffer(buf, 2048));
        c_hold.close();
    }

    // contains() reads the same map that set() writes, so it must wait for the
    // session lock instead of returning while another request holds it
    CHECK(contains_returned_while_held == false);

    app.stop();
} // session_contains_locks_session


TEST_CASE("bug_quick_repeated_request")
{
    SimpleApp app;
    std::uint8_t explicitTimeout = 200;
    app.timeout(explicitTimeout);

    CROW_ROUTE(app, "/")
    ([&] {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        return "hello";
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    std::string sendmsg = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";

    auto start = std::chrono::high_resolution_clock::now();

    asio::io_context ic;
    {
        std::vector<std::future<void>> v;
        for (int i = 0; i < 5; i++)
        {
            v.push_back(async(launch::async, [&] {
                HttpClient c(LOCALHOST_ADDRESS, 45451);

                for (int j = 0; j < 5; j++)
                {
                    c.send(sendmsg);

                    auto resp = c.receive();
                    CHECK("hello" == resp.substr(resp.length() - 5));
                }
            }));
        }
    }

    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::seconds testDuration = std::chrono::duration_cast<std::chrono::seconds>(end - start);

    CHECK(testDuration.count() < explicitTimeout);

    app.stop();
} // bug_quick_repeated_request

TEST_CASE("simple_url_params")
{
    SimpleApp app;

    query_string last_url_params;

    CROW_ROUTE(app, "/params")
    ([&last_url_params](const crow::request& req) {
        last_url_params = std::move(req.url_params);
        return "OK";
    });

    /// params?h=1&foo=bar&lol&count[]=1&count[]=4&pew=5.2

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    // check empty params
    HttpClient::request(LOCALHOST_ADDRESS, 45451,
                        "GET /params\r\n\r\n");

    stringstream ss;
    ss << last_url_params;

    CHECK("[  ]" == ss.str());

    // check single presence
    HttpClient::request(LOCALHOST_ADDRESS, 45451,
                        "GET /params?foobar\r\n\r\n");
    CHECK(last_url_params.get("missing") == nullptr);
    CHECK(last_url_params.get("foobar") != nullptr);
    CHECK(last_url_params.get_list("missing").empty());

    // check multiple presence
    HttpClient::request(LOCALHOST_ADDRESS, 45451,
                        "GET /params?foo&bar&baz\r\n\r\n");

    CHECK(last_url_params.get("missing") == nullptr);
    CHECK(last_url_params.get("foo") != nullptr);
    CHECK(last_url_params.get("bar") != nullptr);
    CHECK(last_url_params.get("baz") != nullptr);

    // check single value
    HttpClient::request(LOCALHOST_ADDRESS, 45451,
                        "GET /params?hello=world\r\n\r\n");
    CHECK(string(last_url_params.get("hello")) == "world");

    // check multiple value
    HttpClient::request(LOCALHOST_ADDRESS, 45451,
                        "GET /params?hello=world&left=right&up=down\r\n\r\n");
    query_string mutable_params(last_url_params);

    CHECK(string(mutable_params.get("hello")) == "world");
    CHECK(string(mutable_params.get("left")) == "right");
    CHECK(string(mutable_params.get("up")) == "down");

    std::string z = mutable_params.pop("left");
    CHECK(z == "right");
    CHECK(mutable_params.get("left") == nullptr);

    // check multiple value, multiple types
    HttpClient::request(LOCALHOST_ADDRESS, 45451,
                        "GET /params?int=100&double=123.45&boolean=1\r\n\r\n");

    CHECK(utility::lexical_cast<int>(last_url_params.get("int")) == 100);
    REQUIRE_THAT(123.45, Catch::Matchers::WithinAbs(utility::lexical_cast<double>(last_url_params.get("double")), 1e-9));
    CHECK(utility::lexical_cast<bool>(last_url_params.get("boolean")));

    // check single array value
    HttpClient::request(LOCALHOST_ADDRESS, 45451,
                        "GET /params?tmnt[]=leonardo\r\n\r\n");
    CHECK(last_url_params.get("tmnt") == nullptr);
    CHECK(last_url_params.get_list("tmnt").size() == 1);
    CHECK(string(last_url_params.get_list("tmnt")[0]) == "leonardo");

    // check multiple array value
    HttpClient::request(LOCALHOST_ADDRESS, 45451,
                        "GET /params?tmnt[]=leonardo&tmnt[]=donatello&tmnt[]=raphael\r\n\r\n");

    CHECK(last_url_params.get_list("tmnt").size() == 3);
    CHECK(string(last_url_params.get_list("tmnt")[0]) == "leonardo");
    CHECK(string(last_url_params.get_list("tmnt")[1]) == "donatello");
    CHECK(string(last_url_params.get_list("tmnt")[2]) == "raphael");
    CHECK(last_url_params.pop_list("tmnt").size() == 3);
    CHECK(last_url_params.get_list("tmnt").size() == 0);

    // check dictionary value
    HttpClient::request(LOCALHOST_ADDRESS, 45451,
                        "GET /params?kees[one]=vee1&kees[two]=vee2&kees[three]=vee3\r\n\r\n");
    CHECK(last_url_params.get_dict("kees").size() == 3);
    CHECK(string(last_url_params.get_dict("kees")["one"]) == "vee1");
    CHECK(string(last_url_params.get_dict("kees")["two"]) == "vee2");
    CHECK(string(last_url_params.get_dict("kees")["three"]) == "vee3");
    CHECK(last_url_params.pop_dict("kees").size() == 3);
    CHECK(last_url_params.get_dict("kees").size() == 0);

    app.stop();
} // simple_url_params

TEST_CASE("route_dynamic")
{
    SimpleApp app;
    int x = 1;
    app.route_dynamic("/")([&] {
        x = 2;
        return "";
    });

    app.route_dynamic("/set4")([&](const request&) {
        x = 4;
        return "";
    });
    app.route_dynamic("/set5")([&](const request&, response& res) {
        x = 5;
        res.end();
    });

    app.route_dynamic("/set_int/<int>")([&](int y) {
        x = y;
        return "";
    });

    try
    {
        app.route_dynamic("/invalid_test/<double>/<path>")([]() {
            return "";
        });
        FAIL_CHECK();
    }
    catch (std::exception&)
    {}

    // app is in an invalid state when route_dynamic throws an exception.
    try
    {
        app.validate();
        FAIL_CHECK();
    }
    catch (std::exception&)
    {}

    {
        request req;
        response res;
        req.url = "/";
        app.handle_full(req, res);
        CHECK(x == 2);
    }
    {
        request req;
        response res;
        req.url = "/set_int/42";
        app.handle_full(req, res);
        CHECK(x == 42);
    }
    {
        request req;
        response res;
        req.url = "/set5";
        app.handle_full(req, res);
        CHECK(x == 5);
    }
    {
        request req;
        response res;
        req.url = "/set4";
        app.handle_full(req, res);
        CHECK(x == 4);
    }
} // route_dynamic

TEST_CASE("named_route")
{
    SimpleApp app;

    CROW_ROUTE(app, "/hello/<int>")("hello", [](int) {
        return "hi";
    });

    app.validate();
} // named_route

TEST_CASE("multipart")
{
    //
    //--CROW-BOUNDARY
    //Content-Disposition: form-data; name=\"hello\"
    //
    //world
    //--CROW-BOUNDARY
    //Content-Disposition: form-data; name=\"world\"
    //
    //hello
    //--CROW-BOUNDARY
    //Content-Disposition: form-data; name=\"multiline\"
    //
    //text
    //text
    //text
    //--CROW-BOUNDARY--
    //

    std::string test_string = "--CROW-BOUNDARY\r\nContent-Disposition: form-data; name=\"hello\"\r\n\r\nworld\r\n--CROW-BOUNDARY\r\nContent-Disposition: form-data; name=\"world\"\r\n\r\nhello\r\n--CROW-BOUNDARY\r\nContent-Disposition: form-data; name=\"multiline\"\r\n\r\ntext\ntext\ntext\r\n--CROW-BOUNDARY--\r\n";

    SimpleApp app;

    CROW_ROUTE(app, "/multipart")
    ([](const crow::request& req, crow::response& res) {
        multipart::message msg(req);
        res.body = msg.dump();
        res.end();
    });

    app.validate();

    {
        request req;
        response res;

        req.url = "/multipart";
        req.add_header("Content-Type", "multipart/form-data; boundary=CROW-BOUNDARY");
        req.body = test_string;

        app.handle_full(req, res);

        CHECK(test_string == res.body);


        multipart::message msg(req);
        CHECK("hello" == msg.get_part_by_name("world").body);
        CHECK("form-data" == msg.get_part_by_name("hello").get_header_object("Content-Disposition").value);
    }

    // Check with `"` encapsulating the boundary (.NET clients do this)
    {
        request req;
        response res;

        req.url = "/multipart";
        req.add_header("Content-Type", "multipart/form-data; boundary=\"CROW-BOUNDARY\"");
        req.body = test_string;

        app.handle_full(req, res);

        CHECK(test_string == res.body);
    }

    //Test against empty boundary
    {
        request req;
        response res;
        req.url = "/multipart";
        req.add_header("Content-Type", "multipart/form-data; boundary=");
        req.body = test_string;

        app.handle_full(req, res);

        CHECK(res.code == 400);
        CHECK(res.body == "Empty boundary in multipart message");

    }

    //Boundary that differs from actual boundary
    {
        const char alphabet[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
        std::random_device dev;
        std::mt19937 rng(dev());
        std::uniform_int_distribution<std::mt19937::result_type> dist(0, sizeof(alphabet) - 2);
        std::uniform_int_distribution<std::mt19937::result_type> boundary_sizes(1, 50);
        std::array<std::string, 100> test_boundaries;

        for (auto& boundary : test_boundaries)
        {
            const size_t boundary_size = boundary_sizes(rng);
            boundary.reserve(boundary_size);
            for (size_t idx = 0; idx < boundary_size; idx++)
                boundary.push_back(alphabet[dist(rng)]);
        }

        for (const auto& boundary : test_boundaries)
        {
            request req;
            response res;

            req.url = "/multipart";
            req.add_header("Content-Type", "multipart/form-data; boundary=" + boundary);
            req.body = test_string;

            app.handle_full(req, res);

            CHECK(res.code == 400);
            CHECK(res.body == "Unable to find delimiter in multipart message. Probably ill-formed body");
        }
    }
} // multipart


TEST_CASE("multipart_name_header_missing_issue_1192") {
    //
    //--CROW-BOUNDARY
    //Content-Disposition: form-data;
    //
    //world
    //--CROW-BOUNDARY
    //Content-Disposition: form-data;
    //
    //hello
    //--CROW-BOUNDARY
    //Content-Disposition: form-data;
    //
    //text
    //text
    //text
    //--CROW-BOUNDARY--
    //

    std::string test_string = "--CROW-BOUNDARY\r\nContent-Disposition: form-data; \r\n\r\nworld\r\n--CROW-BOUNDARY\r\nContent-Disposition: form-data; \r\n\r\nhello\r\n--CROW-BOUNDARY\r\nContent-Disposition: form-data; \r\n\r\ntext\ntext\ntext\r\n--CROW-BOUNDARY--\r\n";

    SimpleApp app;

    CROW_ROUTE(app, "/multipart")
    ([](const crow::request& req, crow::response& res) {
        multipart::message msg(req);
        res.body = msg.dump();
        res.end();
    });

    app.validate();

    {
        request req;
        response res;

        req.url = "/multipart";
        req.add_header("Content-Type", "multipart/form-data; boundary=CROW-BOUNDARY");
        req.body = test_string;

        // with the above-mentioned bug we get SIGV here
        app.handle_full(req, res);

        CHECK(res.code == crow::status::BAD_REQUEST);
    }
}

TEST_CASE("multipart_view")
{
    //
    //--CROW-BOUNDARY
    //Content-Disposition: form-data; name=\"hello\"
    //
    //world
    //--CROW-BOUNDARY
    //Content-Disposition: form-data; name=\"world\"
    //
    //hello
    //--CROW-BOUNDARY
    //Content-Disposition: form-data; name=\"multiline\"
    //
    //text
    //text
    //text
    //--CROW-BOUNDARY--
    //

    std::string test_string = "--CROW-BOUNDARY\r\nContent-Disposition: form-data; name=\"hello\"\r\n\r\nworld\r\n--CROW-BOUNDARY\r\nContent-Disposition: form-data; name=\"world\"\r\n\r\nhello\r\n--CROW-BOUNDARY\r\nContent-Disposition: form-data; name=\"multiline\"\r\n\r\ntext\ntext\ntext\r\n--CROW-BOUNDARY--\r\n";

    SimpleApp app;

    CROW_ROUTE(app, "/multipart")
    ([](const crow::request& req, crow::response& res) {
        multipart::message_view msg(req);
        res.body = msg.dump();
        res.end();
    });

    app.validate();

    {
        request req;
        response res;

        req.url = "/multipart";
        req.add_header("Content-Type", "multipart/form-data; boundary=CROW-BOUNDARY");
        req.body = test_string;

        app.handle_full(req, res);

        CHECK(test_string == res.body);


        multipart::message_view msg(req);
        CHECK("hello" == msg.get_part_by_name("world").body);
        CHECK("form-data" == msg.get_part_by_name("hello").get_header_object("Content-Disposition").value);
    }

    // Check with `"` encapsulating the boundary (.NET clients do this)
    {
        request req;
        response res;

        req.url = "/multipart";
        req.add_header("Content-Type", "multipart/form-data; boundary=\"CROW-BOUNDARY\"");
        req.body = test_string;

        app.handle_full(req, res);

        CHECK(test_string == res.body);
    }
} // multipart_view

TEST_CASE("multipart_view_name_header_missing")
{
    // A section whose Content-Disposition carries no `name` parameter used to
    // dereference a past-the-end iterator in parse_body; it must now yield 400.
    std::string test_string = "--CROW-BOUNDARY\r\nContent-Disposition: form-data; \r\n\r\nworld\r\n--CROW-BOUNDARY\r\nContent-Disposition: form-data; \r\n\r\nhello\r\n--CROW-BOUNDARY\r\nContent-Disposition: form-data; \r\n\r\ntext\ntext\ntext\r\n--CROW-BOUNDARY--\r\n";

    SimpleApp app;

    CROW_ROUTE(app, "/multipart")
    ([](const crow::request& req, crow::response& res) {
        multipart::message_view msg(req);
        res.body = msg.dump();
        res.end();
    });

    app.validate();

    {
        request req;
        response res;

        req.url = "/multipart";
        req.add_header("Content-Type", "multipart/form-data; boundary=CROW-BOUNDARY");
        req.body = test_string;

        // with the above-mentioned bug we get SIGV here
        app.handle_full(req, res);

        CHECK(res.code == crow::status::BAD_REQUEST);
    }
} // multipart_view_name_header_missing

TEST_CASE("multipart_view_empty_boundary")
{
    // A Content-Type ending in `boundary=` leaves an empty boundary value.
    // get_boundary used to index to_return[0] on an empty string_view (OOB
    // read) before any check; it must now be rejected with 400 like
    // multipart::message already does.
    SimpleApp app;

    CROW_ROUTE(app, "/multipart")
    ([](const crow::request& req, crow::response& res) {
        multipart::message_view msg(req);
        res.body = msg.dump();
        res.end();
    });

    app.validate();

    {
        request req;
        response res;

        req.url = "/multipart";
        req.add_header("Content-Type", "multipart/form-data; boundary=");
        req.body = "some body";

        app.handle_full(req, res);

        CHECK(res.code == 400);
        CHECK(res.body == "Empty boundary in multipart message");
    }
} // multipart_view_empty_boundary

TEST_CASE("multipart_boundary_length_limit")
{
    // RFC 2046 section 5.1.1 limits the boundary to 70 characters.  Longer
    // attacker-chosen boundaries make the delimiter scan in parse_body()
    // quadratic in (body size * boundary length) on near-match input, so
    // both parsers must reject them; a 70-character boundary stays valid.
    const std::string boundary70(70, 'x');
    const std::string boundary71(71, 'x');
    const auto make_body = [](const std::string& boundary) {
        return "--" + boundary +
               "\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nhello\r\n--" +
               boundary + "--\r\n";
    };

    {
        request req;
        req.add_header("Content-Type", "multipart/form-data; boundary=" + boundary70);
        req.body = make_body(boundary70);
        multipart::message msg(req);
        CHECK(msg.parts.size() == 1);
        CHECK(msg.parts[0].body == "hello");
        multipart::message_view msg_view(req);
        CHECK(msg_view.parts.size() == 1);
        CHECK(msg_view.parts[0].body == "hello");
    }
    {
        request req;
        req.add_header("Content-Type", "multipart/form-data; boundary=" + boundary71);
        req.body = make_body(boundary71);
        CHECK_THROWS_AS(multipart::message(req), bad_request);
        CHECK_THROWS_AS(multipart::message_view(req), bad_request);
    }
} // multipart_boundary_length_limit

TEST_CASE("send_file")
{

    struct stat statbuf_cat;
    stat("tests/img/cat.jpg", &statbuf_cat);
    struct stat statbuf_badext;
    stat("tests/img/filewith.badext", &statbuf_badext);

    SimpleApp app;

    CROW_STATIC_FILE(app, "/jpg", "tests/img/cat.jpg");
    CROW_STATIC_FILE(app, "/jpg2", "tests/img/cat2.jpg"); // This file is nonexistent on purpose

    // Explicit route to add more informations
    CROW_ROUTE(app, "/jpg3")
    ([](const crow::request&, crow::response& res) {
        res.set_static_file_info(
                    "tests/img/cat.jpg",
                    "application/octet-stream"); // Set Content-Type explicitly
        res.end();
    });

    // Bad Extension test
    CROW_STATIC_FILE(app, "/filewith.badext", "tests/img/filewith.badext");

    app.validate();

    //File not found check
    {
        request req;
        response res;

        req.url = "/jpg2";

        app.handle_full(req, res);


        CHECK(404 == res.code);
    }

    //Headers check
    {
        request req;
        response res;

        req.url = "/jpg";
        req.http_ver_major = 1;

        app.handle_full(req, res);

        CHECK(200 == res.code);

        CHECK(res.headers.count("Content-Type"));
        if (res.headers.count("Content-Type"))
            CHECK("image/jpeg" == res.headers.find("Content-Type")->second);

        CHECK(res.headers.count("Content-Length"));
        if (res.headers.count("Content-Length"))
            CHECK(to_string(statbuf_cat.st_size) == res.headers.find("Content-Length")->second);
    }

    // Explicit Content-Type:
    {
        request req;
        response res;

        req.url = "/jpg3";
        req.http_ver_major = 1;

        app.handle_full(req, res);

        CHECK(200 == res.code);

        CHECK(res.headers.count("Content-Type"));
        if (res.headers.count("Content-Type"))
            CHECK("application/octet-stream" == res.headers.find("Content-Type")->second);

        CHECK(res.headers.count("Content-Length"));
        if (res.headers.count("Content-Length"))
            CHECK(to_string(statbuf_cat.st_size) == res.headers.find("Content-Length")->second);
    }

    //Unknown extension check
    {
        request req;
        response res;

        req.url = "/filewith.badext";
        req.http_ver_major = 1;

        CHECK_NOTHROW(app.handle_full(req, res));
        CHECK(200 == res.code);
        CHECK(res.headers.count("Content-Type"));
        if (res.headers.count("Content-Type"))
            CHECK("text/plain" == res.headers.find("Content-Type")->second);

        CHECK(res.headers.count("Content-Length"));
        if (res.headers.count("Content-Length"))
            CHECK(to_string(statbuf_badext.st_size) == res.headers.find("Content-Length")->second);
    }
} // send_file

TEST_CASE("head_response_has_no_body")
{
    struct stat statbuf_cat;
    stat("tests/img/cat.jpg", &statbuf_cat);

    SimpleApp app;

    CROW_STATIC_FILE(app, "/jpg", "tests/img/cat.jpg");

    CROW_ROUTE(app, "/error404")
    ([](const request&, response& res) {
        res.code = 404;
        res.end();
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    asio::io_context is;

    auto make_request = [&](const std::string& rq) {
        asio::ip::tcp::socket c(is);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
        c.send(asio::buffer(rq));
        std::string fullString{};
        asio_error_code error;
        char buffer[1024];
        while (true)
        {
            size_t len = c.read_some(asio::buffer(buffer), error);

            if (error == asio::error::eof)
            {
                break;
            }
            else if (error)
            {
                throw system_error(error);
            }

            fullString.append(buffer, len);
        }
        c.close();
        return fullString;
    };

    // a HEAD response for a static file must send the file's Content-Length
    // without the file content following the header block
    {
        auto res = make_request("HEAD /jpg HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        const size_t header_end = res.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(res.find("Content-Length: " + to_string(statbuf_cat.st_size)) != std::string::npos);
        CHECK(res.substr(header_end + 4).empty());
    }

    // a HEAD error response must not carry the default error body
    {
        auto res = make_request("HEAD /error404 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        const size_t header_end = res.find("\r\n\r\n");
        REQUIRE(header_end != std::string::npos);
        CHECK(res.find("HTTP/1.1 404 Not Found") == 0);
        CHECK(res.substr(header_end + 4).empty());
    }

    app.stop();
} // head_response_has_no_body

TEST_CASE("stream_response")
{
    SimpleApp app;


    const std::string keyword_ = "hello";
    const size_t repetitions = 250000;
    const size_t key_response_size = keyword_.length() * repetitions;

    std::string key_response;

    for (size_t i = 0; i < repetitions; i++)
        key_response += keyword_;

    CROW_ROUTE(app, "/test")
    ([&key_response](const crow::request&, crow::response& res) {
        res.body = key_response;
        res.end();
    });

    app.validate();

    // running the test on a separate thread to allow the client to sleep
    std::thread runTest([&app, &key_response, key_response_size, keyword_]() {
        auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
        app.wait_for_server_start();
        asio::io_context io_context;
        std::string sendmsg;

        //Total bytes received
        size_t received = 0;
        sendmsg = "GET /test HTTP/1.0\r\n\r\n";
        {
            asio::streambuf b;

            asio::ip::tcp::socket c(io_context);
            c.connect(asio::ip::tcp::endpoint(
              asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
            c.send(asio::buffer(sendmsg));

            // consuming the headers, since we don't need those for the test
            static char buf[2048];
            size_t received_headers_bytes = 0;

            // Magic number is 102. It's the size of the headers, which is at
            // least how much we need to read. Since the header size may change
            // and break the test, we read twice as much as the header and
            // search in the received data for the first occurrence of keyword_.
            const size_t headers_bytes_and_some = 102 * 2;
            while (received_headers_bytes < headers_bytes_and_some)
                received_headers_bytes += c.receive(asio::buffer(buf + received_headers_bytes,
                                                                 sizeof(buf) / sizeof(buf[0]) - received_headers_bytes));

            const std::string::size_type header_end_pos = std::string(buf, received_headers_bytes).find(keyword_);
            received += received_headers_bytes - header_end_pos; // add any extra that might have been received to the proper received count

            while (received < key_response_size)
            {
                asio::streambuf::mutable_buffers_type bufs = b.prepare(16384);

                size_t n(0);
                n = c.receive(bufs);
                b.commit(n);
                received += n;

                std::istream istream(&b);
                std::string s;
                istream >> s;

                CHECK(key_response.substr(received - n, n) == s);
            }
        }
        app.stop();
    });
    runTest.join();
} // stream_response

#ifdef CROW_ENABLE_COMPRESSION
TEST_CASE("zlib_compression")
{
    static char buf_deflate[2048];
    static char buf_gzip[2048];

    SimpleApp app_deflate, app_gzip;

    std::string expected_string = "Although moreover mistaken kindness me feelings do be marianne. Son over own nay with tell they cold upon are. "
                                  "Cordial village and settled she ability law herself. Finished why bringing but sir bachelor unpacked any thoughts. "
                                  "Unpleasing unsatiable particular inquietude did nor sir. Get his declared appetite distance his together now families. "
                                  "Friends am himself at on norland it viewing. Suspected elsewhere you belonging continued commanded she.";

    // test deflate
    CROW_ROUTE(app_deflate, "/test_compress")
    ([&]() {
        return expected_string;
    });

    CROW_ROUTE(app_deflate, "/test")
    ([&](const request&, response& res) {
        res.compressed = false;

        res.body = expected_string;
        res.end();
    });

    // test gzip
    CROW_ROUTE(app_gzip, "/test_compress")
    ([&]() {
        return expected_string;
    });

    CROW_ROUTE(app_gzip, "/test")
    ([&](const request&, response& res) {
        res.compressed = false;

        res.body = expected_string;
        res.end();
    });

    auto t1 = app_deflate.bindaddr(LOCALHOST_ADDRESS).port(45451).use_compression(compression::algorithm::DEFLATE).run_async();
    auto t2 = app_gzip.bindaddr(LOCALHOST_ADDRESS).port(45452).use_compression(compression::algorithm::GZIP).run_async();

    app_deflate.wait_for_server_start();
    app_gzip.wait_for_server_start();

    std::string test_compress_msg = "GET /test_compress\r\nAccept-Encoding: gzip, deflate\r\n\r\n";
    std::string test_compress_no_header_msg = "GET /test_compress\r\n\r\n";
    std::string test_none_msg = "GET /test\r\n\r\n";

    auto inflate_string = [](std::string const& deflated_string) -> const std::string {
        std::string inflated_string;
        Bytef tmp[8192];

        z_stream zstream{};
        zstream.avail_in = deflated_string.size();
        // Nasty const_cast but zlib won't alter its contents
        zstream.next_in = const_cast<Bytef*>(reinterpret_cast<Bytef const*>(deflated_string.c_str()));
        // Initialize with automatic header detection, for gzip support
        if (::inflateInit2(&zstream, MAX_WBITS | 32) == Z_OK)
        {
            do
            {
                zstream.avail_out = sizeof(tmp);
                zstream.next_out = &tmp[0];

                auto ret = ::inflate(&zstream, Z_NO_FLUSH);
                if (ret == Z_OK || ret == Z_STREAM_END)
                {
                    std::copy(&tmp[0], &tmp[sizeof(tmp) - zstream.avail_out], std::back_inserter(inflated_string));
                }
                else
                {
                    // Something went wrong with inflate; make sure we return an empty string
                    inflated_string.clear();
                    break;
                }

            } while (zstream.avail_out == 0);

            // Free zlib's internal memory
            ::inflateEnd(&zstream);
        }

        return inflated_string;
    };

    asio::io_context ic;
    {
        // Compression
        {
            asio::ip::tcp::socket socket[2] = {asio::ip::tcp::socket(ic), asio::ip::tcp::socket(ic)};
            socket[0].connect(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
            socket[1].connect(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 45452));

            socket[0].send(asio::buffer(test_compress_msg));
            socket[1].send(asio::buffer(test_compress_msg));

            socket[0].receive(asio::buffer(buf_deflate, 2048));
            socket[1].receive(asio::buffer(buf_gzip, 2048));

            std::string response_deflate;
            std::string response_gzip;

            for (unsigned i{0}; i < 2048; i++)
            {
                if (buf_deflate[i] == 0)
                {
                    bool end = true;
                    for (unsigned j = i; j < 2048; j++)
                    {
                        if (buf_deflate[j] != 0)
                        {
                            end = false;
                            break;
                        }
                    }
                    if (end)
                    {
                        response_deflate.push_back(0);
                        response_deflate.push_back(0);
                        break;
                    }
                }
                response_deflate.push_back(buf_deflate[i]);
            }

            for (unsigned i{0}; i < 2048; i++)
            {
                if (buf_gzip[i] == 0)
                {
                    bool end = true;
                    for (unsigned j = i; j < 2048; j++)
                    {
                        if (buf_gzip[j] != 0)
                        {
                            end = false;
                            break;
                        }
                    }
                    if (end)
                    {
                        response_deflate.push_back(0);
                        response_deflate.push_back(0);
                        break;
                    }
                }
                response_gzip.push_back(buf_gzip[i]);
            }

            response_deflate = inflate_string(response_deflate.substr(response_deflate.find("\r\n\r\n") + 4));
            response_gzip = inflate_string(response_gzip.substr(response_gzip.find("\r\n\r\n") + 4));

            socket[0].close();
            socket[1].close();
            CHECK(expected_string == response_deflate);
            CHECK(expected_string == response_gzip);
        }
        // No Header (thus no compression)
        {
            asio::ip::tcp::socket socket[2] = {asio::ip::tcp::socket(ic), asio::ip::tcp::socket(ic)};
            socket[0].connect(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
            socket[1].connect(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 45452));

            socket[0].send(asio::buffer(test_compress_no_header_msg));
            socket[1].send(asio::buffer(test_compress_no_header_msg));

            socket[0].receive(asio::buffer(buf_deflate, 2048));
            socket[1].receive(asio::buffer(buf_gzip, 2048));

            std::string response_deflate(buf_deflate);
            std::string response_gzip(buf_gzip);
            response_deflate = response_deflate.substr(response_deflate.find("\r\n\r\n") + 4);
            response_gzip = response_gzip.substr(response_gzip.find("\r\n\r\n") + 4);

            socket[0].close();
            socket[1].close();
            CHECK(expected_string == response_deflate);
            CHECK(expected_string == response_gzip);
        }
        // No compression
        {
            asio::ip::tcp::socket socket[2] = {asio::ip::tcp::socket(ic), asio::ip::tcp::socket(ic)};
            socket[0].connect(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
            socket[1].connect(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 45452));

            socket[0].send(asio::buffer(test_none_msg));
            socket[1].send(asio::buffer(test_none_msg));

            socket[0].receive(asio::buffer(buf_deflate, 2048));
            socket[1].receive(asio::buffer(buf_gzip, 2048));

            std::string response_deflate(buf_deflate);
            std::string response_gzip(buf_gzip);
            response_deflate = response_deflate.substr(response_deflate.find("\r\n\r\n") + 4);
            response_gzip = response_gzip.substr(response_gzip.find("\r\n\r\n") + 4);

            socket[0].close();
            socket[1].close();
            CHECK(expected_string == response_deflate);
            CHECK(expected_string == response_gzip);
        }
    }

    app_deflate.stop();
    app_gzip.stop();
} // zlib_compression

// Regression test: response::compressed = false applies to one response only. It was never reset,
// so on a keep-alive connection every later response was sent uncompressed too.
TEST_CASE("keepalive_compressed_flag_applies_to_one_response")
{
    SimpleApp app;

    const std::string text(512, 'a');

    CROW_ROUTE(app, "/plain")
    ([&](const request&, response& res) {
        res.compressed = false;
        res.body = text;
        res.end();
    });

    CROW_ROUTE(app, "/compress")
    ([&]() {
        return text;
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).use_compression(compression::algorithm::GZIP).run_async();
    app.wait_for_server_start();

    HttpClient c(LOCALHOST_ADDRESS, 45451);

    c.send("GET /plain HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: gzip\r\n\r\n");
    auto resp1 = c.receive();
    CHECK(resp1.find("HTTP/1.1 200 OK") == 0);
    CHECK(resp1.find("Content-Encoding") == std::string::npos);

    c.send("GET /compress HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: gzip\r\n\r\n");
    auto resp2 = c.receive();
    CHECK(resp2.find("HTTP/1.1 200 OK") == 0);
    CHECK(resp2.find("Content-Encoding: gzip") != std::string::npos);

    app.stop();
} // keepalive_compressed_flag_applies_to_one_response

// Regression test for #848: compressed = false was lost when the handler returned the response by value.
TEST_CASE("compressed_flag_kept_on_returned_response")
{
    SimpleApp app;

    const std::string text(512, 'a');

    CROW_ROUTE(app, "/plain")
    ([&]() {
        response res(text);
        res.compressed = false;
        return res;
    });

    CROW_ROUTE(app, "/compress")
    ([&]() {
        return response(text);
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).use_compression(compression::algorithm::GZIP).run_async();
    app.wait_for_server_start();

    {
        HttpClient c(LOCALHOST_ADDRESS, 45451);
        c.send("GET /plain HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: gzip\r\n\r\n");
        auto resp = c.receive();
        CHECK(resp.find("HTTP/1.1 200 OK") == 0);
        CHECK(resp.find("Content-Encoding") == std::string::npos);
    }

    {
        HttpClient c(LOCALHOST_ADDRESS, 45451);
        c.send("GET /compress HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: gzip\r\n\r\n");
        auto resp = c.receive();
        CHECK(resp.find("HTTP/1.1 200 OK") == 0);
        CHECK(resp.find("Content-Encoding: gzip") != std::string::npos);
    }

    app.stop();
} // compressed_flag_kept_on_returned_response
#endif

TEST_CASE("catchall")
{
    SimpleApp app;
    SimpleApp app2;

    CROW_ROUTE(app, "/place")
    ([]() {
        return "place";
    });

    CROW_CATCHALL_ROUTE(app)
    ([](response& res) {
        res.body = "!place";
    });

    CROW_ROUTE(app2, "/place")
    ([]() {
        return "place";
    });

    app.validate();
    app2.validate();

    {
        request req;
        response res;

        req.url = "/place";

        app.handle_full(req, res);

        CHECK(200 == res.code);
    }

    {
        request req;
        response res;

        req.url = "/another_place";

        app.handle_full(req, res);

        CHECK(404 == res.code);
        CHECK("!place" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/place";

        app2.handle_full(req, res);

        CHECK(200 == res.code);
    }

    {
        request req;
        response res;

        req.url = "/another_place";

        app2.handle_full(req, res);

        CHECK(404 == res.code);
    }
} // catchall


TEST_CASE("catchall_check_full_handling")
{
    struct NotLocalMiddleware {
        bool before_handle_called{false};
        bool after_handle_called{false};

        struct context {
        };

        void before_handle(request& /*req*/, response& /*res*/, context& /*ctx*/) {
            before_handle_called = true;
        }

        void after_handle(request& /*req*/, response& /*res*/, context& /*ctx*/) {
            after_handle_called = true;
        }
    };

    App<NotLocalMiddleware> app;
    bool headers_empty=true;
    CROW_ROUTE(app, "/")
    ([]() {
        return "works!";
    });

    CROW_CATCHALL_ROUTE(app) ([&headers_empty](const crow::request& req,response& res) {
        headers_empty = req.headers.empty();
        auto req_h = req.headers;
        auto res_h = res.headers;
        res.add_header("bla","bla_val");
        res.body = "bla_body";

    });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).server_name("lol").run_async();
    app.wait_for_server_start();

    {
        // call not handled url to get response from catch_all handler
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                        "GET /catch_all HTTP/1.0\r\nHost: localhost\r\n\r\n");

        CHECK(resp.find("bla") != std::string::npos);

        auto global_middleware = app.get_middleware<NotLocalMiddleware>();
        CHECK(global_middleware.after_handle_called==true);
        CHECK(global_middleware.before_handle_called==true);
        CHECK(headers_empty==false);

    }

    app.stop();
} // local_middleware

// Regression test: a catchall handler that returns a value (overloads 1 & 2 of CatchallRule)
// must not leave response::completed_ as true after the first request on a keep-alive connection.
// Before the fix, Router::handle() called res.end() unconditionally, but the CatchallRule wrapper
// also called res.end() — the first end() sent the response and cleared completed_ back to false
// via res.clear(); the second end() then set completed_=true with no cleanup callback, poisoning
// the connection so all subsequent requests on the same socket bypassed the router and returned 404.
TEST_CASE("catchall_keepalive_return_value_handler")
{
    SimpleApp app;

    CROW_CATCHALL_ROUTE(app)
    ([](const crow::request&) {
        return response(200, "ok");
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    // Reuse the same TCP connection for two requests (HTTP/1.1 keep-alive by default).
    // Before the fix, the second request would be answered with 404 because completed_
    // was left as true on the Connection's response object after the first request.
    HttpClient c(LOCALHOST_ADDRESS, 45451);
    const std::string req = "GET /any HTTP/1.1\r\nHost: localhost\r\n\r\n";

    c.send(req);
    auto resp1 = c.receive();
    CHECK(resp1.find("200 OK") != std::string::npos);

    c.send(req);
    auto resp2 = c.receive();
    CHECK(resp2.find("200 OK") != std::string::npos);

    app.stop();
} // catchall_keepalive_return_value_handler

// Regression test: a request completed before it is routed (HEAD to an unknown route, OPTIONS)
// still runs the after_handle of the global middlewares. The middleware context was only created
// in Connection::handle(), so on a keep-alive connection these after handlers ran on the previous
// request's context, and the CookieParser sent the cookie set for the previous request again.
TEST_CASE("keepalive_early_completed_request_gets_fresh_middleware_context")
{
    App<CookieParser> app;

    CROW_ROUTE(app, "/login")
    ([&](const request& req) {
        auto& ctx = app.get_context<CookieParser>(req);
        ctx.set_cookie("session", "set-for-login-only");
        return "ok";
    });

    CROW_ROUTE(app, "/")
    ([] {
        return "root";
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    auto second_response_after_login = [](const std::string& second) {
        HttpClient c(LOCALHOST_ADDRESS, 45451);

        c.send("GET /login HTTP/1.1\r\nHost: localhost\r\n\r\n");
        auto resp1 = c.receive();
        CHECK(resp1.find("Set-Cookie: session=set-for-login-only") != std::string::npos);

        c.send(second);
        return c.receive();
    };

    {
        auto resp = second_response_after_login("HEAD /unknown HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(resp.find("HTTP/1.1 404 Not Found") == 0);
        CHECK(resp.find("Set-Cookie") == std::string::npos);
    }

    {
        auto resp = second_response_after_login("OPTIONS / HTTP/1.1\r\nHost: localhost\r\n\r\n");
#ifdef CROW_RETURNS_OK_ON_HTTP_OPTIONS_REQUEST
        CHECK(resp.find("HTTP/1.1 200 OK") == 0);
#else
        CHECK(resp.find("HTTP/1.1 204 No Content") == 0);
#endif
        CHECK(resp.find("Allow: ") != std::string::npos);
        CHECK(resp.find("Set-Cookie") == std::string::npos);
    }

    app.stop();
} // keepalive_early_completed_request_gets_fresh_middleware_context

// Regression test: the HEAD flags of a response (skip_body, manual_length_header) were only reset
// when the response was ended through the router's completion handler. A HEAD request answered
// otherwise (by a global middleware's before_handle, or the 400 for a missing Host header) left
// them set, and the next response on the keep-alive connection was sent without its body.
TEST_CASE("keepalive_head_response_does_not_drop_next_body")
{
    struct DenyMiddleware
    {
        struct context
        {};

        void before_handle(request& req, response& res, context&)
        {
            if (req.get_header_value("X-Deny") == "1")
            {
                res.code = 403;
                res.end();
            }
        }

        void after_handle(request&, response&, context&)
        {}
    };

    App<DenyMiddleware> app;

    CROW_ROUTE(app, "/")
    ([] {
        return "root";
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    auto get_after_head = [](const std::string& head, const std::string& expected_status) {
        HttpClient c(LOCALHOST_ADDRESS, 45451);

        c.send(head);
        auto resp1 = c.receive();
        CHECK(resp1.find(expected_status) == 0);

        c.send("GET / HTTP/1.1\r\nHost: localhost\r\n\r\n");
        return c.receive();
    };

    {
        auto resp = get_after_head("HEAD / HTTP/1.1\r\nHost: localhost\r\nX-Deny: 1\r\n\r\n", "HTTP/1.1 403 Forbidden");
        CHECK(resp.find("HTTP/1.1 200 OK") == 0);
        CHECK(resp.find("Content-Length: 4\r\n") != std::string::npos);
        CHECK(resp.substr(resp.find("\r\n\r\n") + 4) == "root");
    }

    {
        auto resp = get_after_head("HEAD / HTTP/1.1\r\n\r\n", "HTTP/1.1 400 Bad Request");
        CHECK(resp.find("HTTP/1.1 200 OK") == 0);
        CHECK(resp.find("Content-Length: 4\r\n") != std::string::npos);
        CHECK(resp.substr(resp.find("\r\n\r\n") + 4) == "root");
    }

    app.stop();
} // keepalive_head_response_does_not_drop_next_body

// Regression test: Connection::handle() added a "connection: Keep-Alive" header to the response
// after the handler returned. A handler that ends the response right away has already sent and
// cleared it by then, so the header was left on the next response of the connection, even on one
// the connection is closed after (an HTTP/1.0 request without keep-alive). The response writer
// adds the header itself, once, when the request keeps the connection alive.
TEST_CASE("keepalive_header_does_not_leak_into_next_response")
{
    SimpleApp app;

    CROW_ROUTE(app, "/")
    ([](const request&, response& res) {
        res.body = "root";
        res.end();
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    HttpClient c(LOCALHOST_ADDRESS, 45451);

    c.send("GET / HTTP/1.1\r\nHost: localhost\r\n\r\n");
    auto resp1 = c.receive();
    CHECK(resp1.find("HTTP/1.1 200 OK") == 0);
    CHECK(resp1.find("\r\nConnection: Keep-Alive\r\n") != std::string::npos);
    CHECK(resp1.find("Keep-Alive") == resp1.rfind("Keep-Alive"));

    c.send("GET / HTTP/1.0\r\n\r\n");
    auto resp2 = c.receive();
    CHECK(resp2.find("HTTP/1.1 200 OK") == 0);
    CHECK(resp2.find("Keep-Alive") == std::string::npos);

    app.stop();
} // keepalive_header_does_not_leak_into_next_response

TEST_CASE("blueprint")
{
    SimpleApp app;
    crow::Blueprint bp("bp_prefix", "cstat", "ctemplate");
    crow::Blueprint bp_not_sub("bp_prefix_second");
    crow::Blueprint sub_bp("bp2", "csstat", "cstemplate");
    crow::Blueprint sub_sub_bp("bp3");

    CROW_BP_ROUTE(sub_bp, "/hello")
    ([]() {
        return "Hello world!";
    });

    CROW_BP_ROUTE(bp_not_sub, "/hello")
    ([]() {
        return "Hello world!";
    });

    CROW_BP_ROUTE(sub_sub_bp, "/hi")
    ([]() {
        return "Hi world!";
    });

    CROW_BP_CATCHALL_ROUTE(sub_bp)
    ([]() {
        return response(200, "WRONG!!");
    });

    app.register_blueprint(bp);
    app.register_blueprint(bp_not_sub);
    bp.register_blueprint(sub_bp);
    sub_bp.register_blueprint(sub_sub_bp);

    app.add_blueprint();
    app.add_static_dir();
    app.validate();

    {
        request req;
        response res;

        req.url = "/bp_prefix/bp2/hello";

        app.handle_full(req, res);

        CHECK("Hello world!" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/bp_prefix_second/hello";

        app.handle_full(req, res);

        CHECK("Hello world!" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/bp_prefix/bp2/bp3/hi";

        app.handle_full(req, res);

        CHECK("Hi world!" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/bp_prefix/nonexistent";

        app.handle_full(req, res);

        CHECK(404 == res.code);
    }

    {
        request req;
        response res;

        req.url = "/bp_prefix_second/nonexistent";

        app.handle_full(req, res);

        CHECK(404 == res.code);
    }

    {
        request req;
        response res;

        req.url = "/bp_prefix/bp2/nonexistent";

        app.handle_full(req, res);

        CHECK(200 == res.code);
        CHECK("WRONG!!" == res.body);
    }

    {
        request req;
        response res;

        req.url = "/bp_prefix/bp2/bp3/nonexistent";

        app.handle_full(req, res);

        CHECK(200 == res.code);
        CHECK("WRONG!!" == res.body);
    }
} // blueprint

// Regression test for an out-of-bounds read in Router::get_found_bp.
// When a parent blueprint registers no route of its own (as happens when
// static-directory routes are not added, e.g. under CROW_DISABLE_STATIC_DIR),
// no trie node carries the parent's own index, so a 404 under one of its child
// blueprints leaves the child's parent-relative index as the first entry of
// found.blueprint_indices. get_found_bp indexed the router's top-level
// blueprint vector with that value without a bounds check, reading past the
// end when the index exceeded the number of top-level blueprints.
TEST_CASE("blueprint_catchall_oob")
{
    SimpleApp app;
    Blueprint parent("parent_bp");
    Blueprint child_a("child_a");
    Blueprint child_b("child_b");

    CROW_BP_ROUTE(child_a, "/ping")
    ([]() {
        return "a";
    });
    CROW_BP_ROUTE(child_b, "/ping")
    ([]() {
        return "b";
    });

    parent.register_blueprint(child_a); // index 0 within parent
    parent.register_blueprint(child_b); // index 1 within parent
    app.register_blueprint(parent);     // single top-level blueprint

    CROW_CATCHALL_ROUTE(app)
    ([](crow::response& res) {
        res.code = 404;
        res.body = "global catchall";
        res.end();
    });

    // Deliberately skip add_blueprint()/add_static_dir() so the parent has no
    // route of its own, matching the CROW_DISABLE_STATIC_DIR code path.
    app.validate();

    request req;
    response res;
    req.url = "/parent_bp/child_b/nope";
    app.handle_full(req, res);

    CHECK(404 == res.code);
    CHECK("global catchall" == res.body);
}

// Regression test for #569: Trie::find moved the blueprint index vector out
// when it reached the end of the URL and popped an index after every child
// it tried, even when that child had not pushed one. A 404 under a nested
// blueprint then lost the blueprint's indices and fell back to the global
// catchall instead of the blueprint's own.
TEST_CASE("blueprint_catchall_after_param_routes")
{
    SimpleApp app;
    Blueprint parent("parent_bp");
    Blueprint child("child_bp");

    CROW_BP_ROUTE(child, "/<int>/x")
    ([](int) {
        return "int";
    });
    CROW_BP_ROUTE(child, "/<string>/y")
    ([](const std::string&) {
        return "string";
    });
    CROW_BP_CATCHALL_ROUTE(child)
    ([]() {
        return response(200, "child catchall");
    });

    parent.register_blueprint(child);
    app.register_blueprint(parent);

    CROW_CATCHALL_ROUTE(app)
    ([](crow::response& res) {
        res.code = 404;
        res.body = "global catchall";
        res.end();
    });

    app.add_blueprint();
    app.add_static_dir();
    app.validate();

    auto get = [&app](const std::string& url) {
        request req;
        response res;
        req.url = url;
        app.handle_full(req, res);
        return res;
    };

    // "1" matches both <int> and <string>, and neither route continues with "/z".
    auto res = get("/parent_bp/child_bp/1/z");
    CHECK(200 == res.code);
    CHECK("child catchall" == res.body);

    // The URL ends on the <string> node, which has no rule of its own.
    res = get("/parent_bp/child_bp/abc");
    CHECK(200 == res.code);
    CHECK("child catchall" == res.body);

    res = get("/parent_bp/child_bp/1/x");
    CHECK(200 == res.code);
    CHECK("int" == res.body);

    res = get("/parent_bp/child_bp/1/y");
    CHECK(200 == res.code);
    CHECK("string" == res.body);
} // blueprint_catchall_after_param_routes

TEST_CASE("exception_handler")
{
    SimpleApp app;

    CROW_ROUTE(app, "/get_error")
    ([&]() -> std::string {
        throw std::runtime_error("some error occurred");
    });

    CROW_ROUTE(app, "/get_no_error")
    ([&]() {
        return "Hello world";
    });

    app.validate();

    {
        request req;
        response res;

        req.url = "/get_error";
        app.handle_full(req, res);

        CHECK(500 == res.code);
        CHECK(res.body.empty());
    }

    {
        request req;
        response res;

        req.url = "/get_no_error";
        app.handle_full(req, res);

        CHECK(200 == res.code);
        CHECK(res.body.find("Hello world") != std::string::npos);
    }

    app.exception_handler([](crow::response& res) {
        try
        {
            throw;
        }
        catch (const std::exception& e)
        {
            res = response(501, e.what());
        }
    });

    {
        request req;
        response res;

        req.url = "/get_error";
        app.handle_full(req, res);

        CHECK(501 == res.code);
        CHECK(res.body.find("some error occurred") != std::string::npos);
    }

    {
        request req;
        response res;

        req.url = "/get_no_error";
        app.handle_full(req, res);

        CHECK(200 == res.code);
        CHECK(res.body.find("some error occurred") == std::string::npos);
        CHECK(res.body.find("Hello world") != std::string::npos);
    }
} // exception_handler

TEST_CASE("get_port")
{
    SimpleApp app;

    constexpr std::uint16_t port = 12345;

    auto _ = app.port(port).run_async();

    app.wait_for_server_start();
    CHECK(app.port() == port);
    app.stop();

} // get_port

TEST_CASE("remote_port")
{
    static std::uint16_t reported_port = 0;

    SimpleApp app;

    CROW_ROUTE(app, "/")
    ([](const request& req) {
        reported_port = req.remote_port;
        return "A";
    });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    HttpClient client(LOCALHOST_ADDRESS, app.port());
    const std::uint16_t client_port = client.local_port();
    client.send("GET / HTTP/1.0\r\n\r\n");
    const std::string response = client.receive();

    app.stop();

    CHECK(response.find("200 OK") != std::string::npos);
    CHECK(client_port != 0);
    CHECK(reported_port == client_port);

} // remote_port

TEST_CASE("remote_address_of_unconnected_socket")
{
    // Once the peer resets the connection, getpeername fails with ENOTCONN (issue #791).
    asio::io_context ic;
    SocketAdaptor adaptor(ic, nullptr);
    adaptor.raw_socket().open(asio::ip::tcp::v4());

    std::string address = "unset";
    CHECK_NOTHROW(address = adaptor.address());
    CHECK(address.empty());
    CHECK(adaptor.remote_port() == 0);
} // remote_address_of_unconnected_socket

TEST_CASE("reset_connections_do_not_crash_workers")
{
    // Counts the "Worker Crash" lines that an exception escaping a handler produces.
    class CrashCounter : public crow::ILogHandler
    {
    public:
        void log(const std::string& message, crow::LogLevel /*level*/) override
        {
            if (message.find("Worker Crash") != std::string::npos)
                crashes_++;
        }

        int crashes() const { return crashes_; }

    private:
        std::atomic<int> crashes_{0};
    };

    const crow::LogLevel saved_level = crow::logger::get_current_log_level();
    crow::logger::setLogLevel(crow::LogLevel::Error);
    CrashCounter counter;
    crow::logger::setHandler(&counter);

    SimpleApp app;
    CROW_ROUTE(app, "/")
    ([] {
        return "A";
    });
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    // Send a request and reset the connection at once, so the server often handles the
    // request after the socket is gone (issue #791).
    asio::io_context ic;
    const asio::ip::tcp::endpoint endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), app.port());
    const std::string request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    for (int i = 0; i < 2000; i++)
    {
        asio::ip::tcp::socket c(ic);
        c.connect(endpoint);
        c.set_option(asio::socket_base::linger(true, 0));
        asio::write(c, asio::buffer(request));
        c.close();
    }

    // The server still answers a well-behaved client.
    HttpClient client(LOCALHOST_ADDRESS, app.port());
    client.send("GET / HTTP/1.0\r\n\r\n");
    const std::string response = client.receive();
    app.stop();

    static crow::CerrLogHandler cerr_handler;
    crow::logger::setHandler(&cerr_handler);
    crow::logger::setLogLevel(saved_level);

    CHECK(response.find("200 OK") != std::string::npos);
    CHECK(counter.crashes() == 0);
} // reset_connections_do_not_crash_workers

TEST_CASE("response_ended_after_handler_returned")
{
    // The handler returns without ending the response, and the response is ended
    // later on the connection's io_context, as in a long poll (issue #1311).
    SimpleApp app;
    CROW_ROUTE(app, "/")
    ([](const crow::request& req, crow::response& res) {
        asio::post(*req.io_context, [&res] {
            res.end("ended later");
        });
    });
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    // HTTP/1.1 keeps the connection open after the response, HTTP/1.0 closes it.
    for (const std::string request : {"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n",
                                      "GET / HTTP/1.0\r\n\r\n"})
    {
        HttpClient client(LOCALHOST_ADDRESS, app.port());
        client.send(request);
        const std::string response = client.receive();
        CHECK(response.find("200 OK") != std::string::npos);
        CHECK(response.find("ended later") != std::string::npos);
    }
    app.stop();
} // response_ended_after_handler_returned

TEST_CASE("timeout")
{
    auto test_timeout = [](const std::uint8_t timeout) {
        static char buf[2048];

        SimpleApp app;

        CROW_ROUTE(app, "/")
        ([]() {
            return "hello";
        });

        auto _ = app.bindaddr(LOCALHOST_ADDRESS).timeout(timeout).port(45451).run_async();

        app.wait_for_server_start();
        asio::io_context ic;
        std::string sendmsg = "GET /\r\n\r\n";
        future_status status;

        {
            asio::ip::tcp::socket c(ic);
            c.connect(asio::ip::tcp::endpoint(
              asio::ip::make_address(LOCALHOST_ADDRESS), 45451));

            auto receive_future = async(launch::async, [&]() {
                asio_error_code ec;
                c.receive(asio::buffer(buf, 2048), 0, ec);
                return ec;
            });
            status = receive_future.wait_for(std::chrono::seconds(timeout - 1));
            CHECK(status == future_status::timeout);

            status = receive_future.wait_for(chrono::seconds(3));
            CHECK(status == future_status::ready);
            CHECK(receive_future.get() == asio::error::eof);

            c.close();
        }
        {
            asio::ip::tcp::socket c(ic);
            c.connect(asio::ip::tcp::endpoint(
              asio::ip::make_address(LOCALHOST_ADDRESS), 45451));

            size_t received;
            auto receive_future = async(launch::async, [&]() {
                asio_error_code ec;
                received = c.receive(asio::buffer(buf, 2048), 0, ec);
                return ec;
            });
            status = receive_future.wait_for(std::chrono::seconds(timeout - 1));
            CHECK(status == future_status::timeout);

            c.send(asio::buffer(sendmsg));

            status = receive_future.wait_for(chrono::seconds(3));
            CHECK(status == future_status::ready);
            CHECK(!receive_future.get());
            CHECK("hello" == std::string(buf + received - 5, buf + received));

            c.close();
        }

        app.stop();
    };

    test_timeout(3);
    test_timeout(5);
} // timeout

TEST_CASE("task_timer")
{
    using work_guard_type = asio::executor_work_guard<asio::io_context::executor_type>;

    asio::io_context io_context;
    work_guard_type work_guard(io_context.get_executor());
    thread io_thread([&io_context]() {
        io_context.run();
    });

    bool a = false;
    bool b = false;

    crow::detail::task_timer timer(io_context, std::chrono::milliseconds(100));
    CHECK(timer.get_default_timeout() == 5);
    timer.set_default_timeout(9);
    CHECK(timer.get_default_timeout() == 9);

    timer.schedule([&a]() {
        a = true;
    },
                   5);
    timer.schedule([&b]() {
        b = true;
    });

    asio::steady_timer t(io_context);
    asio_error_code ec;

    t.expires_after(3 * timer.get_tick_length());
    t.wait(ec);
    // we are at 3 ticks, nothing be changed yet
    CHECK(!ec);
    CHECK(a == false);
    CHECK(b == false);
    t.expires_after(3 * timer.get_tick_length());
    t.wait(ec);
    // we are at 3+3 = 6 ticks, so first task_timer handler should have runned
    CHECK(!ec);
    CHECK(a == true);
    CHECK(b == false);

    t.expires_after(5 * timer.get_tick_length());
    t.wait(ec);
    //we are at 3+3 +5 = 11 ticks, both task_timer handlers shoudl have run now
    CHECK(!ec);
    CHECK(a == true);
    CHECK(b == true);

    io_context.stop();
    io_thread.join();
} // task_timer

TEST_CASE("http2_upgrade_is_ignored")
{
    // Crow does not support HTTP/2 so upgrade headers must be ignored
    // relevant RFC: https://datatracker.ietf.org/doc/html/rfc7540#section-3.2

    static char buf[5012];

    SimpleApp app;
    CROW_ROUTE(app, "/echo").methods("POST"_method)([](crow::request const& req) {
        return req.body;
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();

    app.wait_for_server_start();
    asio::io_context ic;

    auto make_request = [&](const std::string& rq) {
        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
        c.send(asio::buffer(rq));
        c.receive(asio::buffer(buf, 2048));
        c.close();
        return std::string(buf);
    };

    std::string request =
      "POST /echo HTTP/1.1\r\n"
      "user-agent: unittest.cpp\r\n"
      "host: " LOCALHOST_ADDRESS ":45451\r\n"
      "content-length: 48\r\n"
      "connection: upgrade\r\n"
      "upgrade: h2c\r\n"
      "\r\n"
      "http2 upgrade is not supported so body is parsed\r\n"
      "\r\n";

    auto res = make_request(request);
    CHECK(res.find("http2 upgrade is not supported so body is parsed") != std::string::npos);
    app.stop();
}

TEST_CASE("chunk_extension_rejects_bare_lf")
{
    static char buf[5012];

    SimpleApp app;
    std::atomic<int> smuggled_hits{0};
    CROW_ROUTE(app, "/echo").methods("POST"_method)([](crow::request const& req) {
        return req.body;
    });
    CROW_ROUTE(app, "/smuggled")
    ([&] {
        smuggled_hits++;
        return "smuggled";
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();

    app.wait_for_server_start();
    asio::io_context ic;

    auto make_request = [&](const std::string& rq) {
        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
        c.send(asio::buffer(rq));
        std::string res;
        asio_error_code ec;
        size_t n = c.receive(asio::buffer(buf, 2048), 0, ec);
        res.assign(buf, n);
        c.close();
        return res;
    };

    // Well-formed chunk extensions are still accepted
    auto res = make_request(
      "POST /echo HTTP/1.1\r\n"
      "host: " LOCALHOST_ADDRESS ":45451\r\n"
      "transfer-encoding: chunked\r\n"
      "\r\n"
      "5;name=\"va lue\"\r\n"
      "hello\r\n"
      "0\r\n"
      "\r\n");
    CHECK(res.find("200 OK") != std::string::npos);
    CHECK(res.find("hello") != std::string::npos);

    // A peer that ends the chunk line at the bare LF sees chunk "xx" followed by
    // a 0x28 byte chunk carrying the GET, so it must not reach the router.
    res = make_request(
      "POST /echo HTTP/1.1\r\n"
      "host: " LOCALHOST_ADDRESS ":45451\r\n"
      "transfer-encoding: chunked\r\n"
      "\r\n"
      "2;\nxx\r\n"
      "28\r\n"
      "0\r\n"
      "\r\n"
      "GET /smuggled HTTP/1.1\r\n"
      "host: a\r\n"
      "\r\n"
      "\r\n"
      "0\r\n"
      "\r\n");
    CHECK(res.find("200 OK") == std::string::npos);
    CHECK(smuggled_hits == 0);

    app.stop();
}

TEST_CASE("duplicate_host_header_is_rejected")
{
    SimpleApp app;
    std::atomic<int> handler_hits{0};
    CROW_ROUTE(app, "/")
    ([&] {
        handler_hits++;
        return "A";
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();

    app.wait_for_server_start();

    // Two Host headers leave the authority ambiguous, so the request must not reach the router.
    auto res = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                   "GET / HTTP/1.1\r\nhost: first.example\r\nhost: second.example\r\n\r\n");
    CHECK(res.find("400 Bad Request") != std::string::npos);

    // Header names are case-insensitive, so this is the same duplicate.
    res = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                              "GET / HTTP/1.1\r\nhost: first.example\r\nHOST: second.example\r\n\r\n");
    CHECK(res.find("400 Bad Request") != std::string::npos);

    // A missing Host header is rejected by the same check.
    res = HttpClient::request(LOCALHOST_ADDRESS, 45451, "GET / HTTP/1.1\r\n\r\n");
    CHECK(res.find("400 Bad Request") != std::string::npos);

    CHECK(handler_hits == 0);

    // A single Host header is still served.
    res = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                              "GET / HTTP/1.1\r\nhost: first.example\r\n\r\n");
    CHECK(res.find("200 OK") != std::string::npos);
    CHECK(handler_hits == 1);

    // The requirement is HTTP/1.1 only, so an HTTP/1.0 request is left alone.
    res = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                              "GET / HTTP/1.0\r\nhost: first.example\r\nhost: second.example\r\n\r\n");
    CHECK(res.find("200 OK") != std::string::npos);
    CHECK(handler_hits == 2);

    app.stop();
}

TEST_CASE("unix_socket")
{
    static char buf[2048];
    static std::uint16_t reported_port = 12345;
    SimpleApp app;
    CROW_ROUTE(app, "/").methods("GET"_method)([](const request& req) {
        reported_port = req.remote_port;
        return "A";
    });

    constexpr const char* socket_path = "unittest.sock";
    std::remove(socket_path);
    auto _ = app.local_socket_path(socket_path).run_async();
    app.wait_for_server_start();

    std::string sendmsg = "GET / HTTP/1.0\r\n\r\n";
    {
        asio::io_context ic;
        asio::local::stream_protocol::socket c(ic);
        c.connect(asio::local::stream_protocol::endpoint(socket_path));

        c.send(asio::buffer(sendmsg));

        size_t recved = c.receive(asio::buffer(buf, 2048));
        CHECK('A' == buf[recved - 1]);
    }
    app.stop();
    CHECK(reported_port == 0);
} // unix_socket

TEST_CASE("option_header_passed_in_full")
{
    const std::string ServerName = "AN_EXTREMELY_UNIQUE_SERVER_NAME";

    crow::App<crow::CORSHandler>
      app;

    app.get_middleware<crow::CORSHandler>() //
      .global()
      .allow_credentials()
      .expose("X-Total-Pages", "X-Total-Entries", "Content-Disposition");

    app.server_name(ServerName);


    CROW_ROUTE(app, "/echo").methods(crow::HTTPMethod::Options)([]() {
        crow::response response{};
        response.add_header("Key", "Value");
        return response;
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();

    app.wait_for_server_start();

    asio::io_context is;

    auto make_request = [&](const std::string& rq) {
        asio::ip::tcp::socket c(is);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), 45451));
        c.send(asio::buffer(rq));
        std::string fullString{};
        asio_error_code error;
        char buffer[1024];
        while (true)
        {
            size_t len = c.read_some(asio::buffer(buffer), error);

            if (error == asio::error::eof)
            {
                break;
            }
            else if (error)
            {
                throw system_error(error);
            }

            fullString.append(buffer, len);
        }
        c.close();
        return fullString;
    };

    std::string request =
      "OPTIONS /echo HTTP/1.1\r\n\r\n";

    auto res = make_request(request);
    CHECK(res.find(ServerName) != std::string::npos);
    app.stop();
}


TEST_CASE("inject_header_via_set_haeder")
{
    crow::SimpleApp app;

    CROW_ROUTE(app, "/")
    ([](crow::response &res) {
        res.write("Hello, world!");
        res.set_header("X-Custom", "safe\r\nInjected: yes");
        res.add_header("X-Custom2", "safe\r\nInjected: yes");

        res.end();
        //return "Hello, world!";
    });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).server_name("lol").run_async();
    app.wait_for_server_start();

    {
        //
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,
                                        "GET / HTTP/1.0\r\nHost: localhost\r\n\r\n");

        CHECK(resp.find("\r\nInjected") == std::string::npos);
    }

    app.stop();
}

// Tests the low-level apply_tcp_socket_options function to verify that
// TCP_NODELAY can be enabled.
TEST_CASE("TCP_NODELAY_socket_option_apply_enable")
{
    crow::detail::socket::tcp_socket_options enable_options;
    enable_options.no_delay = true;

    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(enable_options) == true);
}

// Tests the low-level apply_tcp_socket_options function to verify that
// TCP_NODELAY can be disabled.
TEST_CASE("TCP_NODELAY_socket_option_apply_disable")
{
    crow::detail::socket::tcp_socket_options disable_options;
    disable_options.no_delay = false;

    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(disable_options) == false);
}

// Tests that HTTP socket TCP_NODELAY defaults to false (disabled)
TEST_CASE("TCP_NODELAY_http_api_defaults")
{
    crow::SimpleApp app;

    CROW_ROUTE(app, "/")([] {
        return "ok";
    });

    app.validate();

    // Default should be false (no_delay disabled)
    auto http_options = app.tcp_socket_options();
    CHECK(http_options.no_delay == false);
    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(http_options) == false);
}

// Tests that HTTP socket TCP_NODELAY can be enabled via tcp_nodelay(true) API
TEST_CASE("TCP_NODELAY_http_api_enabled")
{
    crow::SimpleApp app;

    CROW_ROUTE(app, "/")([] {
        return "ok";
    });

    app.validate();

    // Enable TCP_NODELAY
    app.tcp_nodelay(true);
    auto http_options = app.tcp_socket_options();
    CHECK(http_options.no_delay == true);

    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(http_options) == true);
}

// Tests that HTTP socket TCP_NODELAY can be disabled via tcp_nodelay(false) API
TEST_CASE("TCP_NODELAY_http_api_disabled")
{
    crow::SimpleApp app;

    CROW_ROUTE(app, "/")([] {
        return "ok";
    });

    app.validate();

    // Enable first, then disable
    app.tcp_nodelay(true);
    app.tcp_nodelay(false);
    auto http_options = app.tcp_socket_options();
    CHECK(http_options.no_delay == false);

    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(http_options) == false);
}

// Tests that WebSocket socket TCP_NODELAY defaults to false (disabled)
TEST_CASE("TCP_NODELAY_websocket_api_defaults")
{
    crow::SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
        .onopen([&](crow::websocket::connection&){})
        .onmessage([&](crow::websocket::connection&, const std::string&, bool){});

    app.validate();

    // Default should be false (no_delay disabled)
    auto ws_options = app.websocket_tcp_socket_options();
    CHECK(ws_options.no_delay == false);
    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(ws_options) == false);
}

// Tests that WebSocket socket TCP_NODELAY can be enabled via websocket_tcp_nodelay(true) API
TEST_CASE("TCP_NODELAY_websocket_api_enabled")
{
    crow::SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
        .onopen([&](crow::websocket::connection&){})
        .onmessage([&](crow::websocket::connection&, const std::string&, bool){});

    app.validate();

    // Enable TCP_NODELAY
    app.websocket_tcp_nodelay(true);
    auto ws_options = app.websocket_tcp_socket_options();
    CHECK(ws_options.no_delay == true);

    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(ws_options) == true);
}

// Tests that WebSocket socket TCP_NODELAY can be disabled via websocket_tcp_nodelay(false) API
TEST_CASE("TCP_NODELAY_websocket_api_disabled")
{
    crow::SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
        .onopen([&](crow::websocket::connection&){})
        .onmessage([&](crow::websocket::connection&, const std::string&, bool){});

    app.validate();

    // Enable first, then disable
    app.websocket_tcp_nodelay(true);
    app.websocket_tcp_nodelay(false);
    auto ws_options = app.websocket_tcp_socket_options();
    CHECK(ws_options.no_delay == false);

    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(ws_options) == false);
}

// Smoke test to verify HTTP server starts and handles requests correctly
// with TCP_NODELAY enabled on HTTP sockets
TEST_CASE("TCP_NODELAY_http_smoke_test")
{
    crow::SimpleApp app;

    CROW_ROUTE(app, "/")([] {
        return "ok";
    });

    app.validate();

    // Test with TCP_NODELAY enabled
    app.tcp_nodelay(true);
    
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    auto response = HttpClient::request(LOCALHOST_ADDRESS,
                                        app.port(),
                                        "GET / HTTP/1.0\r\n"
                                        "Host: localhost\r\n"
                                        "\r\n");

    app.stop();
    CHECK(response.find("200 OK") != std::string::npos);
    CHECK(response.find("ok") != std::string::npos);
}

// Smoke test to verify WebSocket upgrade handshake succeeds and connections work
// correctly with TCP_NODELAY enabled on WebSocket sockets
TEST_CASE("TCP_NODELAY_websocket_smoke_test")
{
    crow::SimpleApp app;

    std::string received_message;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
        .onopen([&](crow::websocket::connection& conn){
            conn.send_text("Hello WebSocket");
        })
        .onmessage([&](crow::websocket::connection& conn, const std::string& data, bool /*is_binary*/){
            received_message = data;
            conn.send_text("Echo: " + data);
        })
        .onclose([&](crow::websocket::connection&, const std::string&, uint16_t){});

    app.validate();

    // Test with TCP_NODELAY enabled for WebSocket
    app.websocket_tcp_nodelay(true);
    
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    asio::io_context ic;
    asio::ip::tcp::socket socket(ic);
    socket.connect(asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));

    std::string upgrade_request =
        "GET /ws HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n";

    socket.send(asio::buffer(upgrade_request));

    std::vector<char> response_buffer(4096);
    size_t bytes_received = socket.receive(asio::buffer(response_buffer));
    std::string response(response_buffer.begin(), response_buffer.begin() + bytes_received);

    CHECK(response.find("101") != std::string::npos);
    CHECK(response.find("Upgrade") != std::string::npos);

    socket.close();
    app.stop();
}

TEST_CASE("TCP_NODELAY_tcp_socket_logs_no_warning")
{
    const crow::LogLevel saved_level = crow::logger::get_current_log_level();
    crow::logger::setLogLevel(crow::LogLevel::Warning);
    LogCapture capture;
    crow::logger::setHandler(&capture);

    crow::detail::socket::tcp_socket_options options;
    options.no_delay = true;
    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(options) == true);
    options.no_delay = false;
    CHECK(is_tcp_nodelay_enabled_for_connection_after_apply(options) == false);

    static crow::CerrLogHandler cerr_handler;
    crow::logger::setHandler(&cerr_handler);
    crow::logger::setLogLevel(saved_level);

    CHECK(count_lines_containing(capture.lines(), "TCP_NODELAY") == 0);
}

TEST_CASE("TCP_NODELAY_unix_socket_warns_only_when_requested")
{
    asio::io_context io_context;
    asio::local::stream_protocol::socket socket(io_context);

    const crow::LogLevel saved_level = crow::logger::get_current_log_level();
    crow::logger::setLogLevel(crow::LogLevel::Warning);
    LogCapture capture;
    crow::logger::setHandler(&capture);

    crow::detail::socket::tcp_socket_options options;
    options.no_delay = false;
    crow::detail::socket::apply_tcp_socket_options(socket, options);
    const auto lines_not_requested = capture.lines();
    options.no_delay = true;
    crow::detail::socket::apply_tcp_socket_options(socket, options);
    const auto lines_requested = capture.lines();

    static crow::CerrLogHandler cerr_handler;
    crow::logger::setHandler(&cerr_handler);
    crow::logger::setLogLevel(saved_level);

    CHECK(count_lines_containing(lines_not_requested, "TCP_NODELAY") == 0);
    CHECK(count_lines_containing(lines_requested, "TCP_NODELAY requested but not supported") == 1);
}

TEST_CASE("TCP_NODELAY_http_server_logs_no_warning")
{
    const crow::LogLevel saved_level = crow::logger::get_current_log_level();
    crow::logger::setLogLevel(crow::LogLevel::Warning);
    LogCapture capture;
    crow::logger::setHandler(&capture);

    {
        crow::SimpleApp app;
        CROW_ROUTE(app, "/")([] {
            return "ok";
        });
        app.tcp_nodelay(true);

        auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
        struct StopApp
        {
            crow::SimpleApp& app;
            ~StopApp() { app.stop(); }
        } stop_app{app};
        app.wait_for_server_start();

        auto response = HttpClient::request(LOCALHOST_ADDRESS,
                                            app.port(),
                                            "GET / HTTP/1.0\r\n"
                                            "Host: localhost\r\n"
                                            "\r\n");
        CHECK(response.find("200 OK") != std::string::npos);
    }

    static crow::CerrLogHandler cerr_handler;
    crow::logger::setHandler(&cerr_handler);
    crow::logger::setLogLevel(saved_level);

    CHECK(count_lines_containing(capture.lines(), "TCP_NODELAY") == 0);
}

#ifdef CROW_ENABLE_SSL
TEST_CASE("TCP_NODELAY_ssl_stream_apply")
{
    asio::io_context io_context;
    asio::ip::tcp::acceptor acceptor(io_context,
                                     asio::ip::tcp::endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), 0));

    asio::ip::tcp::socket client_socket(io_context);
    client_socket.connect(acceptor.local_endpoint());

    asio::ssl::context ctx(asio::ssl::context::sslv23);
    asio::ssl::stream<asio::ip::tcp::socket> server_stream(io_context, ctx);
    acceptor.accept(server_stream.lowest_layer());

    const crow::LogLevel saved_level = crow::logger::get_current_log_level();
    crow::logger::setLogLevel(crow::LogLevel::Warning);
    LogCapture capture;
    crow::logger::setHandler(&capture);

    crow::detail::socket::tcp_socket_options options;
    asio::ip::tcp::no_delay enabled;
    asio::ip::tcp::no_delay disabled;

    options.no_delay = true;
    crow::detail::socket::apply_tcp_socket_options(server_stream, options);
    server_stream.lowest_layer().get_option(enabled);

    options.no_delay = false;
    crow::detail::socket::apply_tcp_socket_options(server_stream, options);
    server_stream.lowest_layer().get_option(disabled);

    static crow::CerrLogHandler cerr_handler;
    crow::logger::setHandler(&cerr_handler);
    crow::logger::setLogLevel(saved_level);

    CHECK(enabled.value() == true);
    CHECK(disabled.value() == false);
    CHECK(count_lines_containing(capture.lines(), "TCP_NODELAY") == 0);
}

TEST_CASE("TCP_NODELAY_ssl_server_logs_no_warning")
{
    std::system("openssl req -newkey rsa:2048 -x509 -sha256 -days 1 -nodes -out nodelay.crt -keyout nodelay.key -subj \"/CN=127.0.0.1\"");

    bool enabled = GENERATE(true, false);
    CAPTURE(enabled);

    const crow::LogLevel saved_level = crow::logger::get_current_log_level();
    crow::logger::setLogLevel(crow::LogLevel::Warning);
    LogCapture capture;
    crow::logger::setHandler(&capture);

    {
        crow::SimpleApp app;
        CROW_ROUTE(app, "/")([] {
            return "ok";
        });
        CROW_WEBSOCKET_ROUTE(app, "/ws")
          .onmessage([](crow::websocket::connection&, const std::string&, bool) {});
        app.tcp_nodelay(enabled).websocket_tcp_nodelay(enabled);

        auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).ssl_file("nodelay.crt", "nodelay.key").run_async();
        struct StopApp
        {
            crow::SimpleApp& app;
            ~StopApp() { app.stop(); }
        } stop_app{app};
        app.wait_for_server_start();

        asio::ssl::context ctx(asio::ssl::context::sslv23);
        asio::io_context ioc;
        const asio::ip::tcp::endpoint endpoint(asio::ip::make_address(LOCALHOST_ADDRESS), app.port());

        {
            asio::ssl::stream<asio::ip::tcp::socket> c(ioc, ctx);
            c.lowest_layer().connect(endpoint);
            c.handshake(asio::ssl::stream_base::client);
            asio::write(c, asio::buffer(std::string("GET / HTTP/1.0\r\nHost: localhost\r\n\r\n")));

            std::string http_response;
            char buf[2048];
            asio_error_code ec{};
            while (!ec)
            {
                size_t n = c.read_some(asio::buffer(buf), ec);
                http_response.append(buf, n);
            }
            CHECK(http_response.find("200 OK") != std::string::npos);
        }

        {
            asio::ssl::stream<asio::ip::tcp::socket> c(ioc, ctx);
            c.lowest_layer().connect(endpoint);
            c.handshake(asio::ssl::stream_base::client);
            asio::write(c, asio::buffer(std::string(
                             "GET /ws HTTP/1.1\r\n"
                             "Host: localhost\r\n"
                             "Upgrade: websocket\r\n"
                             "Connection: Upgrade\r\n"
                             "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                             "Sec-WebSocket-Version: 13\r\n"
                             "\r\n")));

            asio::streambuf response;
            asio::read_until(c, response, "\r\n\r\n");
            std::string upgrade_response(asio::buffers_begin(response.data()), asio::buffers_end(response.data()));
            CHECK(upgrade_response.find("101") != std::string::npos);

            asio_error_code ec{};
            c.lowest_layer().close(ec);
        }
    }

    static crow::CerrLogHandler cerr_handler;
    crow::logger::setHandler(&cerr_handler);
    crow::logger::setLogLevel(saved_level);

    CHECK(count_lines_containing(capture.lines(), "TCP_NODELAY") == 0);

    fs::remove("nodelay.crt");
    fs::remove("nodelay.key");
}
#endif

TEST_CASE("Global middleware rejection ignored during WebSocket upgrade")
{
    struct AuthGuard
    {
        struct context
        {};

        void before_handle(crow::request& req,
                           crow::response& res,
                           context&)
        {
            const bool authenticated =
              req.get_header_value("Authorization") ==
              "Bearer valid-token";

            if (!authenticated)
            {
                res.code = 401;
                res.set_header("Content-Type", "text/plain");
                res.body = "AUTHENTICATION_REQUIRED";
                res.end();
            }
        }

        void after_handle(crow::request& /*req*/,
                          crow::response& /*res*/,
                          context&)
        {}
    };

    crow::App<AuthGuard> app;

    std::atomic<bool> websocket_open_called{false};

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onopen([&websocket_open_called](crow::websocket::connection&) {
          websocket_open_called = true;
      });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();

    app.wait_for_server_start();

    auto unauthorized_resp = HttpClient::request(LOCALHOST_ADDRESS,
                                                 45451,
                                                 "GET /ws HTTP/1.1\r\n"
                                                 "Host: 127.0.0.1:18080\r\n"
                                                 "Upgrade: websocket\r\n"
                                                 "Connection: Upgrade\r\n"
                                                 "Sec-WebSocket-Version: 13\r\n"
                                                 "X-Test-ID: ws-unauth\r\n"
                                                 "Sec-WebSocket-Key: P8RNCqS+Eui21l8qAEYczQ==\r\n\r\n");
    // an unauthorized request to websocket url shall return status 401
    // and not call on_open of websocket
    CHECK(unauthorized_resp.find("HTTP/1.1 401 Unauthorized") != std::string::npos);
    CHECK(websocket_open_called == false);
    websocket_open_called = false;

    auto authorized_resp = HttpClient::request(LOCALHOST_ADDRESS,
                                               45451,
                                               "GET /ws HTTP/1.1\r\n"
                                               "Host: 127.0.0.1:18080\r\n"
                                               "Upgrade: websocket\r\n"
                                               "Connection: Upgrade\r\n"
                                               "Sec-WebSocket-Version: 13\r\n"
                                               "X-Test-ID: ws-unauth\r\n"
                                               // we add a valid authentication token here
                                               "Authorization: Bearer valid-token\r\n"
                                               "Sec-WebSocket-Key: P8RNCqS+Eui21l8qAEYczQ==\r\n\r\n");

    // an authorized request to websocket url shall return status 101
    // and shall call on_open of websocket
    CHECK(authorized_resp.find("HTTP/1.1 101 Switching Protocols") != std::string::npos);
    // the 101 is sent before on_open is called, so the client can read it first
    for (int i = 0; i < 100 && !websocket_open_called; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(websocket_open_called == true);

    app.stop();
}

// Regression test: the global middlewares' before_handle ran for an upgrade request, but their
// after_handle did not, so a middleware releasing per-request state there (the SessionMiddleware
// unpinning the session from its cache) never did. When the route did not accept the upgrade,
// the router's answer (404 here) was not sent either.
TEST_CASE("upgrade_request_runs_after_handle_of_global_middlewares")
{
    static std::atomic<int> before_count{0};
    static std::atomic<int> after_count{0};
    before_count = 0;
    after_count = 0;

    struct CountingMiddleware
    {
        struct context
        {};

        void before_handle(crow::request&, crow::response&, context&)
        {
            before_count++;
        }

        void after_handle(crow::request&, crow::response&, context&)
        {
            after_count++;
        }
    };

    crow::App<CountingMiddleware> app;

    CROW_ROUTE(app, "/")
    ([] {
        return "root";
    });

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onopen([](crow::websocket::connection&) {});

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    const std::string upgrade_headers =
      "Host: localhost\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "\r\n";

    {
        // "/" is no websocket route: the router answers the upgrade with a 404
        std::string resp;
        try
        {
            resp = HttpClient::request(LOCALHOST_ADDRESS, 45451, "GET / HTTP/1.1\r\n" + upgrade_headers);
        }
        catch (const std::exception&)
        {
            // the connection was closed without a response
        }
        CHECK(resp.find("HTTP/1.1 404 Not Found") == 0);
        CHECK(resp.find("Keep-Alive") == std::string::npos);
        CHECK(before_count == 1);
        CHECK(after_count == 1);
    }

    {
        HttpClient c(LOCALHOST_ADDRESS, 45451);
        c.send("GET /ws HTTP/1.1\r\n" + upgrade_headers);
        CHECK(c.receive().find("HTTP/1.1 101 Switching Protocols") == 0);

        // the pong is read after the upgrade request was handled
        const char ping[] = "\x89\x80\x00\x00\x00\x00";
        c.send(ping, 6);
        auto pong = c.receive();
        REQUIRE(pong.size() >= 2);
        CHECK((int)(unsigned char)pong[0] == 0x8A);
        CHECK(before_count == 2);
        CHECK(after_count == 2);
    }

    app.stop();
} // upgrade_request_runs_after_handle_of_global_middlewares

TEST_CASE("stack overflow due to deeply nested json input")
{
    // this is linked to security advisory https://github.com/CrowCpp/Crow/security/advisories/GHSA-7x84-xhp8-6cqj
    crow::SimpleApp app;

    CROW_ROUTE(app, "/json").methods("POST"_method)
        ([](const crow::request& req) {
            auto j = crow::json::load(req.body);
            if (!j) return crow::response(400);
            return crow::response(200);
        });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    const int depth = 4000;

    std::string json;
    for (int i = 0; i < depth; i++) {
        json += "{\"a\":";
    }
    json += "1";
    for (int i = 0; i < depth; i++) {
        json += "}";
    }

    std::string req =
        "POST /json HTTP/1.1\r\n"
        "Host: 127.0.0.1:45451\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: " + std::to_string(json.size()) + "\r\n"
        "Connection: close\r\n\r\n" + json;

    //printf("sending %d nested objects (%zu bytes)\n", depth, json.size());
    {
        auto resp = HttpClient::request(LOCALHOST_ADDRESS, 45451,req);
        if (resp.empty()) {
            FAIL("no response. server is dead.\n");
        }
        else {
            // The stack depth of the json parser is now limited to 1024,
            // it returns now correctly with failure, therefore bad request is returned
            CHECK(resp.find("400 Bad Request") != std::string::npos);
        }
    }
    app.stop();
}

static std::string http_request(const std::string& path, const std::string& cookie = "")
{
    std::string raw = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\n";
    if (!cookie.empty())
        raw += "Cookie: session=" + cookie + "\r\n";
    raw += "Connection: close\r\n\r\n";
    std::string response = HttpClient::request(LOCALHOST_ADDRESS,45451,raw);

    return response;
}

static std::string read_file(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

TEST_CASE("crow_filestore_boundary_e2e")
{
    const fs::path base = fs::current_path() / "filestore_boundary_e2e";
    const fs::path store = base / "sessions";
    const fs::path safe_session = store / "safecontrol.json";
    const fs::path outside = base / "outside_admin.json";

    fs::create_directories(store);
    std::ofstream(safe_session, std::ios::trunc) << "{\"role\":\"user\",\"marker\":\"INSIDE_STORE\"}";
    std::ofstream(outside, std::ios::trunc) << "{\"role\":\"admin\",\"marker\":\"OUTSIDE_STORE\"}";

    using Session = crow::SessionMiddleware<crow::FileStore>;
    crow::App<crow::CookieParser, Session> app{Session{crow::FileStore{store.string()}}};

    CROW_ROUTE(app, "/admin")
    ([&](const crow::request& req) {
        auto& session = app.get_context<Session>(req);
        if (session.string("role") != "admin")
            return crow::response(403, "denied");
        return crow::response(200, "PROTECTED_ADMIN_CONTENT");
    });

    CROW_ROUTE(app, "/touch")
    ([&](const crow::request& req) {
        auto& session = app.get_context<Session>(req);
        session.set("touched", true);
        return crow::response(200, "ok");
    });

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    const std::string no_cookie = http_request( "/admin");
    REQUIRE(no_cookie.find("403 Forbidden") != std::string::npos);

    const std::string safe_cookie = http_request("/admin", "safecontrol");
    REQUIRE(safe_cookie.find("403 Forbidden") != std::string::npos);

    // here we try to traversal out of cookie storage directory
    const std::string traversal_cookie = http_request( "/admin", "../outside_admin");
    const std::string traversal_write = http_request( "/touch", "../outside_admin");

    const std::string outside_after = read_file(outside);
    const fs::path canonical_store = fs::weakly_canonical(store);
    const fs::path canonical_outside = fs::weakly_canonical(outside);
    const bool outside_boundary = canonical_outside.parent_path() != canonical_store;
    REQUIRE(canonical_outside.parent_path() != canonical_store);

    // as the cookie name is invalid, you should not get a valid cookie
    // therefore you should not be able to access protected content
    REQUIRE(traversal_cookie.find("PROTECTED_ADMIN_CONTENT") == std::string::npos);
    // you should not be able to access protected content outside of cookies filestore base directory
    REQUIRE(outside_after.find("\"touched\":true") == std::string::npos);

    // code from PoC as cross check
    const bool no_cookie_denied = no_cookie.find("403 Forbidden") != std::string::npos;
    const bool safe_cookie_denied = safe_cookie.find("403 Forbidden") != std::string::npos;
    const bool traversal_admin = traversal_cookie.find("PROTECTED_ADMIN_CONTENT") != std::string::npos;
    const bool traversal_modified = outside_after.find("\"touched\":true") != std::string::npos;

    const bool confirmed = no_cookie_denied && safe_cookie_denied && traversal_admin && traversal_modified && outside_boundary;

    REQUIRE_FALSE(confirmed);
    app.stop();
}

TEST_CASE("crow_filestore_rejects_expired_session")
{
    const fs::path store = fs::current_path() / "filestore_expired_session";
    fs::remove_all(store);
    fs::create_directories(store);

    crow::FileStore file_store{store.string(), 0};
    for (const char* id : {"expired_a", "expired_b", "expired_c", "expired_d"})
    {
        crow::session::CachedSession cn;
        cn.session_id = id;
        cn.requested_refresh = true;
        cn.dirty.insert("role");
        cn.entries["role"].set(std::string("admin"));
        file_store.save(cn);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1100));

    // each load only evicts a few expired sessions, the rest must still be rejected
    for (const char* id : {"expired_a", "expired_b", "expired_c", "expired_d"})
    {
        CHECK_FALSE(file_store.contains(id));
    }
    fs::remove_all(store);
}
      
TEST_CASE("crow_filestore_persisted_expiration")
{
    const fs::path store = fs::current_path() / "filestore_persisted_expiration";
    fs::remove_all(store);
    fs::create_directories(store);

    // .expirations is read back after a restart (possibly after a reboot),
    // so the stored times must be wall-clock times
    const uint64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    std::ofstream(store / "expired.json") << "{}";
    std::ofstream(store / "valid.json") << "{}";
    std::ofstream(store / ".expirations") << "expired " << (now - 60) << "\n"
                                          << "valid " << (now + 3600) << "\n";

    {
        crow::FileStore fs_store{store.string()};
        CHECK_FALSE(fs_store.contains("expired"));
        CHECK(fs_store.contains("valid"));
    }

    fs::remove_all(store);
}

TEST_CASE("Trailing-slash redirects")
{
    // this test is linked to https://github.com/CrowCpp/Crow/security/advisories/GHSA-x6vq-298x-6qgq

    crow::SimpleApp app;
    CROW_ROUTE(app, "/<path>/")([](std::string value) {
        return "path=" + value;
    });

    app.loglevel(crow::LogLevel::Critical);
    auto srv = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();

    auto control = HttpClient::request(LOCALHOST_ADDRESS,
                                       45451,
                                       "GET /safe HTTP/1.1\r\n"
                                       "Host: trusted.example\r\n"
                                       "Connection: close\r\n\r\n");

    REQUIRE(control.find("301")!=std::string::npos);
    REQUIRE(control.find("Location: /safe/")!=std::string::npos);

    auto trigger = HttpClient::request(LOCALHOST_ADDRESS,
                                   45451,
                                   "GET //attacker.example HTTP/1.1\r\n"
                                   "Host: trusted.example\r\n"
                                   "Connection: close\r\n\r\n");

    REQUIRE(trigger.find("301")!=std::string::npos);
    // trigger is protocol relative
    REQUIRE(trigger.find("Location: //attacker.example/")==std::string::npos);
    REQUIRE(trigger.find("Location: /attacker.example/")!=std::string::npos);

    /*
    auto trigger_encoded = HttpClient::request(LOCALHOST_ADDRESS,
                                   45451,
                                   "GET %2F/attacker.example HTTP/1.1\r\n"
                                   "Host: trusted.example\r\n"
                                   "Connection: close\r\n\r\n");
    REQUIRE(trigger_encoded.find("301")!=std::string::npos);
    // trigger is protocol relative
    REQUIRE(trigger_encoded.find("Location: //attacker.example/")==std::string::npos);
    REQUIRE(trigger_encoded.find("Location: /attacker.example/")!=std::string::npos);
    */

    /*trigger_encoded = HttpClient::request(LOCALHOST_ADDRESS,
                                   45451,
                                   "GET /%2Fattacker.example HTTP/1.1\r\n"
                                   "Host: trusted.example\r\n"
                                   "Connection: close\r\n\r\n");
    REQUIRE(trigger_encoded.find("301")!=std::string::npos);
    // trigger is protocol relative
    REQUIRE(trigger_encoded.find("Location: //attacker.example/")==std::string::npos);
    REQUIRE(trigger_encoded.find("Location: /attacker.example/")!=std::string::npos);
    */

    /*
    trigger_encoded = HttpClient::request(LOCALHOST_ADDRESS,
                                   45451,
                                   "GET %2F%2Fattacker.example HTTP/1.1\r\n"
                                   "Host: trusted.example\r\n"
                                   "Connection: close\r\n\r\n");
    REQUIRE(trigger_encoded.find("301")!=std::string::npos);
    // trigger is protocol relative
    REQUIRE(trigger_encoded.find("Location: //attacker.example/")==std::string::npos);
    REQUIRE(trigger_encoded.find("Location: /attacker.example/")!=std::string::npos);
    */

    app.stop();


    REQUIRE(trigger.find("301")!=std::string::npos);
    // trigger is protocol relative
    REQUIRE(trigger.find("Location: //attacker.example/")==std::string::npos);
    REQUIRE(trigger.find("Location: /attacker.example/")!=std::string::npos);
} // local_middleware

