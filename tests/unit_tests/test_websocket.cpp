#include "catch2/catch_all.hpp"

#include "crow.h"
#include <atomic>
#include <cstddef>
#include <thread>

using namespace std;
using namespace crow;

#ifdef CROW_USE_BOOST
namespace asio = boost::asio;
using asio_error_code = boost::system::error_code;
#else
using asio_error_code = asio::error_code;
#endif

#define LOCALHOST_ADDRESS "127.0.0.1"

// Read from the socket until the server closes the connection, giving up after a second.
static std::string read_until_closed(asio::ip::tcp::socket& c, bool& closed)
{
    std::string received;
    char buf[2048];
    closed = false;
    c.non_blocking(true);
    for (int i = 0; i < 100 && !closed; ++i)
    {
        asio_error_code ec;
        received.append(buf, c.receive(asio::buffer(buf, 2048), 0, ec));
        if (ec == asio::error::would_block)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        else if (ec)
            closed = true;
    }
    c.non_blocking(false);
    return received;
}

TEST_CASE("websocket", "[websocket]")
{
    static std::string http_message = 
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    static bool connected{false};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onaccept([&](const crow::request& req, void**) {
          CROW_LOG_INFO << "Accepted websocket with URL " << req.url;
          return true;
      })
      .onopen([&](websocket::connection&) {
          connected = true;
          CROW_LOG_INFO << "Connected websocket and value is " << connected;
      })
      .onmessage([&](websocket::connection& conn, const std::string& message, bool isbin) {
          CROW_LOG_INFO << "Message is \"" << message << '\"';
          if (!isbin && message == "PINGME")
              conn.send_ping("");
          else if (!isbin && message == "Hello")
              conn.send_text("Hello back");
          else if (!isbin && message.empty())
              conn.send_text("");
          else if (isbin && message == "Hello bin")
              conn.send_binary("Hello back bin");
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {
          CROW_LOG_INFO << "Closing websocket";
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), 45451));


    char buf[2048];

    //----------Handshake----------
    {
        std::fill_n(buf, 2048, 0);
        c.send(asio::buffer(http_message));

        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(connected);
    }
    //----------Pong----------
    {
        std::fill_n(buf, 2048, 0);
        char ping_message[2]("\x89");

        c.send(asio::buffer(ping_message, 2));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK((int)(unsigned char)buf[0] == 0x8A);
    }
    //----------Ping----------
    {
        std::fill_n(buf, 2048, 0);
        char not_ping_message[2 + 6 + 1]("\x81\x06"
                                         "PINGME");

        c.send(asio::buffer(not_ping_message, 8));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK((int)(unsigned char)buf[0] == 0x89);
    }
    //----------Text----------
    {
        std::fill_n(buf, 2048, 0);
        char text_message[2 + 5 + 1]("\x81\x05"
                                     "Hello");

        c.send(asio::buffer(text_message, 7));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::string checkstring(std::string(buf).substr(0, 12));
        CHECK(checkstring == "\x81\x0AHello back");
    }
    //----------Empty Text----------
    {
        std::fill_n(buf, 2048, 0);
        char text_message[2 + 0 + 1]("\x81\x00");

        c.send(asio::buffer(text_message, 2));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::string checkstring(std::string(buf).substr(0, 2));
        CHECK(checkstring == text_message);
    }
    //----------Binary----------
    {
        std::fill_n(buf, 2048, 0);
        char bin_message[2 + 9 + 1]("\x82\x09"
                                    "Hello bin");

        c.send(asio::buffer(bin_message, 11));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::string checkstring2(std::string(buf).substr(0, 16));
        CHECK(checkstring2 == "\x82\x0EHello back bin");
    }
    //----------Masked Text----------
    {
        std::fill_n(buf, 2048, 0);
        char text_masked_message[2 + 4 + 5 + 1]("\x81\x85"
                                                "\x67\xc6\x69\x73"
                                                "\x2f\xa3\x05\x1f\x08");

        c.send(asio::buffer(text_masked_message, 11));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::string checkstring3(std::string(buf).substr(0, 12));
        CHECK(checkstring3 == "\x81\x0AHello back");
    }
    //----------Masked Binary----------
    {
        std::fill_n(buf, 2048, 0);
        char bin_masked_message[2 + 4 + 9 + 1]("\x82\x89"
                                               "\x67\xc6\x69\x73"
                                               "\x2f\xa3\x05\x1f\x08\xe6\x0b\x1a\x09");

        c.send(asio::buffer(bin_masked_message, 15));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::string checkstring4(std::string(buf).substr(0, 16));
        CHECK(checkstring4 == "\x82\x0EHello back bin");
    }
    //----------16bit Length Text----------
    {
        std::fill_n(buf, 2048, 0);
        char b16_text_message[2 + 2 + 5 + 1]("\x81\x7E"
                                             "\x00\x05"
                                             "Hello");

        c.send(asio::buffer(b16_text_message, 9));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::string checkstring(std::string(buf).substr(0, 12));
        CHECK(checkstring == "\x81\x0AHello back");
    }
    //----------64bit Length Text----------
    {
        std::fill_n(buf, 2048, 0);
        char b64text_message[2 + 8 + 5 + 1]("\x81\x7F"
                                            "\x00\x00\x00\x00\x00\x00\x00\x05"
                                            "Hello");

        c.send(asio::buffer(b64text_message, 15));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::string checkstring(std::string(buf).substr(0, 12));
        CHECK(checkstring == "\x81\x0AHello back");
    }
    //----------Close----------
    {
        std::fill_n(buf, 2048, 0);
        char close_message[10]("\x88"); //I do not know why, but the websocket code does not read this unless it's longer than 4 or so bytes

        c.send(asio::buffer(close_message, 10));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK((int)(unsigned char)buf[0] == 0x88);
    }

    app.stop();
} // websocket

TEST_CASE("websocket_close", "[websocket]")
{
    static std::string http_message = 
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    static bool connected{false};
    websocket::connection* connection = nullptr;
    uint32_t close_calls = 0;
    uint16_t last_status_code = 0;
    CROW_LOG_INFO << "Setting up app!\n";
    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onaccept([&](const crow::request& req, void**) {
          CROW_LOG_INFO << "Accepted websocket with URL " << req.url;
          return true;
      })
      .onopen([&](websocket::connection& conn) {
          connected = true;
          connection = &conn;
          CROW_LOG_INFO << "Connected websocket and value is " << connected;
      })
      .onmessage([&](websocket::connection& conn, const std::string& message, bool) {
          CROW_LOG_INFO << "Message is \"" << message << '\"';
          if (message == "quit-default")
              conn.close();
          else if (message == "quit-custom")
              conn.close("custom", crow::websocket::StartStatusCodesForPrivateUse + 10u);
          else if (message == "quit-no-status")
              conn.close("", crow::websocket::NoStatusCodePresent);
      })
      .onclose([&](websocket::connection& conn, const std::string&, uint16_t status_code) {
          // There should just be one connection
          CHECK(&conn == connection);
          CHECK_FALSE(conn.get_remote_ip().empty());
          ++close_calls;
          last_status_code = status_code;
          CROW_LOG_INFO << "Closing websocket";
      });

    app.validate();

    CROW_LOG_WARNING << "Starting app!\n";
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45453).run_async();
    app.wait_for_server_start();
    CROW_LOG_WARNING << "App started!\n";
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), 45453));

    CROW_LOG_WARNING << "Connected!\n";

    char buf[2048];

    //----------Handshake----------
    {
        std::fill_n(buf, 2048, 0);
        c.send(asio::buffer(http_message));

        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(connected);
    }

    CHECK(close_calls == 0);

    SECTION("normal close from client")
    {
        std::fill_n(buf, 2048, 0);
        // Close message with, len = 2, status code = 1000
        char close_message[5]("\x88\x02\x03\xE8");
        c.send(asio::buffer(close_message, 4));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK((int)(unsigned char)buf[0] == 0x88);
        CHECK((int)(unsigned char)buf[1] == 0x02);
        CHECK((int)(unsigned char)buf[2] == 0x03);
        CHECK((int)(unsigned char)buf[3] == 0xE8);

        CHECK(close_calls == 1);
        CHECK(last_status_code == 1000);
    }

    SECTION("empty close from client")
    {
        std::fill_n(buf, 2048, 0);
        // Close message with, len = 0, status code = N/A -> To application give no status code present
        char close_message[3]("\x88\x00");

        c.send(asio::buffer(close_message, 2));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK((int)(unsigned char)buf[0] == 0x88);

        CHECK(close_calls == 1);
        CHECK(last_status_code == crow::websocket::NoStatusCodePresent);
    }

    SECTION("close with message from client")
    {
        std::fill_n(buf, 2048, 0);
        // Close message with, len = 2, status code = 1001
        char close_message[9]("\x88\x06\x03\xE9"
                              "fail");

        c.send(asio::buffer(close_message, 8));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK((int)(unsigned char)buf[0] == 0x88);
        CHECK((int)(unsigned char)buf[1] == 0x06);
        CHECK((int)(unsigned char)buf[2] == 0x03);
        CHECK((int)(unsigned char)buf[3] == 0xE9);
        std::string checkstring(std::string(buf).substr(4, 4));
        CHECK(checkstring == "fail");

        CHECK(close_calls == 1);
        CHECK(last_status_code == 1001);
    }

    SECTION("normal close from server")
    {
        //----------Text----------
        std::fill_n(buf, 2048, 0);
        char text_message[2 + 12 + 1]("\x81\x0C"
                                      "quit-default");

        c.send(asio::buffer(text_message, 14));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK((int)(unsigned char)buf[0] == 0x88);
        // length is message + 2 for status code
        CHECK((int)(unsigned char)buf[1] == 0x6);

        uint16_t expected_code = websocket::NormalClosure;
        CHECK((int)(unsigned char)buf[2] == expected_code >> 8);
        CHECK((int)(unsigned char)buf[3] == (expected_code & 0xff));
        std::string checkstring(std::string(buf).substr(4, 4));
        CHECK(checkstring == "quit");

        CHECK(close_calls == 0);

        // Reply with client close
        char client_close_response[9]("\x88\x06\x0\x0quit");
        client_close_response[2] = buf[2];
        client_close_response[3] = buf[3];

        c.send(asio::buffer(client_close_response, 8));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(close_calls == 1);
        CHECK(last_status_code == expected_code);
    }

    SECTION("custom close from server")
    {
        //----------Text----------
        std::fill_n(buf, 2048, 0);
        char text_message[2 + 11 + 1]("\x81\x0B"
                                      "quit-custom");

        c.send(asio::buffer(text_message, 13));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK((int)(unsigned char)buf[0] == 0x88);
        // length is message + 2 for status code
        CHECK((int)(unsigned char)buf[1] == 0x8);
        uint16_t expected_code = 4010;
        CHECK((int)(unsigned char)buf[2] == expected_code >> 8);
        CHECK((int)(unsigned char)buf[3] == (expected_code & 0xff));
        std::string checkstring(std::string(buf).substr(4, 6));
        CHECK(checkstring == "custom");

        CHECK(close_calls == 0);

        // Reply with client close
        char client_close_response[11]("\x88\x08\x0\x0"
                                       "custom");
        client_close_response[2] = buf[2];
        client_close_response[3] = buf[3];

        c.send(asio::buffer(client_close_response, 10));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(close_calls == 1);
        CHECK(last_status_code == expected_code);
    }

    SECTION("close from server without a status code")
    {
        // 1005 must not be sent in a Close frame (RFC 6455 Section 7.4.1): an empty one goes out, and nothing else
        char text_message[2 + 14 + 1]("\x81\x0E"
                                      "quit-no-status");

        c.send(asio::buffer(text_message, 16));
        bool closed = false;
        std::string received = read_until_closed(c, closed);
        CHECK(received == std::string("\x88\x00", 2));
        CHECK_FALSE(closed);

        CHECK(close_calls == 0);

        // Reply with client close
        char client_close_response[3]("\x88\x00");

        c.send(asio::buffer(client_close_response, 2));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(close_calls == 1);
        CHECK(last_status_code == websocket::NoStatusCodePresent);
    }

    CROW_LOG_WARNING << "Stopping app!\n";
    app.stop();
}

TEST_CASE("websocket_remote_port", "[websocket]")
{
    static std::string http_message =
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    std::atomic<uint16_t> reported_port{0};
    std::atomic<bool> connected{false};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onopen([&](websocket::connection& conn) {
          reported_port = conn.get_remote_port();
          connected = true;
      })
      .onmessage([&](websocket::connection&, const std::string&, bool) {})
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {});

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();

    asio::io_context ic;
    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));
    const uint16_t client_port = c.local_endpoint().port();

    char buf[2048];

    //----------Handshake----------
    {
        std::fill_n(buf, 2048, 0);
        c.send(asio::buffer(http_message));

        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(connected);
    }

    // The connection must report the very port the client is connected from.
    CHECK(client_port != 0);
    CHECK(reported_port == client_port);

    c.close();
    app.stop();
}

TEST_CASE("websocket_missing_host", "[websocket]")
{
    static std::string http_message = 
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "\r\n";

    static bool connected{false};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onaccept([&](const crow::request& req, void**) {
          CROW_LOG_INFO << "Accepted websocket with URL " << req.url;
          return true;
      })
      .onopen([&](websocket::connection&) {
          connected = true;
          CROW_LOG_INFO << "Connected websocket and value is " << connected;
      })
      .onmessage([&](websocket::connection& conn, const std::string& message, bool isbin) {
          CROW_LOG_INFO << "Message is \"" << message << '\"';
          if (!isbin && message == "PINGME")
              conn.send_ping("");
          else if (!isbin && message == "Hello")
              conn.send_text("Hello back");
          else if (isbin && message == "Hello bin")
              conn.send_binary("Hello back bin");
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {
          CROW_LOG_INFO << "Closing websocket";
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45471).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), 45471));


    char buf[2048];

    // Handshake should fail
    {
        std::fill_n(buf, 2048, 0);
        c.send(asio::buffer(http_message));

        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(!connected);
    }

    app.stop();
} // websocket

TEST_CASE("websocket_max_payload", "[websocket]")
{
    static std::string http_message = 
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    static bool connected{false};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onopen([&](websocket::connection&) {
          connected = true;
          CROW_LOG_INFO << "Connected websocket and value is " << connected;
      })
      .onmessage([&](websocket::connection& conn, const std::string& message, bool isbin) {
          CROW_LOG_INFO << "Message is \"" << message << '\"';
          if (!isbin && message == "PINGME")
              conn.send_ping("");
          else if (!isbin && message == "Hello")
              conn.send_text("Hello back");
          else if (isbin && message == "Hello bin")
              conn.send_binary("Hello back bin");
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {
          CROW_LOG_INFO << "Closing websocket";
      });

    app.validate();

    auto _ = app.websocket_max_payload(3).bindaddr(LOCALHOST_ADDRESS).port(45461).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), 45461));


    char buf[2048];

    //----------Handshake----------
    {
        std::fill_n(buf, 2048, 0);
        c.send(asio::buffer(http_message));

        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(connected);
    }
    //----------Text----------
    {
        std::fill_n(buf, 2048, 0);
        char text_message[2 + 5 + 1]("\x81\x05"
                                     "Hello");

        c.send(asio::buffer(text_message, 7));
        try
        {
            c.receive(asio::buffer(buf, 2048));
            FAIL_CHECK();
        }
        catch (std::exception& e)
        {
            CROW_LOG_DEBUG << "websocket_max_payload test passed due to the exception: " << e.what();
        }
    }

    asio_error_code ec;
    c.lowest_layer().shutdown(asio::socket_base::shutdown_type::shutdown_both, ec);

    app.stop();
} // websocket_max_payload

TEST_CASE("websocket_subprotocols", "[websocket]")
{
    static std::string http_message = 
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Protocol: myprotocol\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    static websocket::connection* connection = nullptr;
    static bool connected{false};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .subprotocols({"anotherprotocol", "myprotocol"})
      .onaccept([&](const crow::request& req, void**) {
          CROW_LOG_INFO << "Accepted websocket with URL " << req.url;
          return true;
      })
      .onopen([&](websocket::connection& con) {
          connected = true;
          connection = &con;
          CROW_LOG_INFO << "Connected websocket and subprotocol is " << con.get_subprotocol();
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {
          CROW_LOG_INFO << "Closing websocket";
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), 45451));


    char buf[2048];

    //----------Handshake----------
    {
        std::fill_n(buf, 2048, 0);
        c.send(asio::buffer(http_message));

        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(connected);
        CHECK(connection->get_subprotocol() == "myprotocol");
    }

    app.stop();
}

TEST_CASE("websocket_subprotocols_without_whitespace", "[websocket]")
{
    static std::string http_message =
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Protocol: someprotocol,myprotocol\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    static websocket::connection* connection = nullptr;
    static bool connected{false};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .subprotocols({"anotherprotocol", "myprotocol"})
      .onopen([&](websocket::connection& con) {
          connected = true;
          connection = &con;
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {});

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), 45451));

    char buf[2048];

    //----------Handshake----------
    {
        std::fill_n(buf, 2048, 0);
        c.send(asio::buffer(http_message));

        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(connected);
        CHECK(connection->get_subprotocol() == "myprotocol");
        CHECK(std::string(buf).find("Sec-WebSocket-Protocol: myprotocol\r\n") != std::string::npos);
    }

    app.stop();
}

TEST_CASE("websocket_unmatched_subprotocol_is_refused", "[websocket]")
{
    static std::string http_message =
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Protocol: unsupportedprotocol\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    static bool accepted{false};
    static bool connected{false};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .subprotocols({"myprotocol"})
      .onaccept([&](const crow::request&, void**) {
          accepted = true;
          return true;
      })
      .onopen([&](websocket::connection&) {
          connected = true;
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {});

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), 45451));

    //----------Handshake----------
    {
        c.send(asio::buffer(http_message));

        bool closed = false;
        const std::string received = read_until_closed(c, closed);
        CHECK(closed);
        CHECK(received.empty());
        CHECK_FALSE(accepted);
        CHECK_FALSE(connected);
    }

    app.stop();
}

TEST_CASE("mirror_websocket_subprotocols", "[websocket]")
{
    static std::string http_message = 
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Protocol: protocol1, protocol2\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    websocket::connection* connection = nullptr;
    bool connected{false};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .mirrorprotocols()
      .onaccept([&](const crow::request& req, void**) {
          CROW_LOG_INFO << "Accepted websocket with URL " << req.url;
          return true;
      })
      .onopen([&](websocket::connection& con) {
          connected = true;
          connection = &con;
          CROW_LOG_INFO << "Connected websocket and subprotocol is " << con.get_subprotocol();
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {
          CROW_LOG_INFO << "Closing websocket";
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45451).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), 45451));


    char buf[2048];

    //----------Handshake----------
    {
        std::fill_n(buf, 2048, 0);
        c.send(asio::buffer(http_message));

        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(connected);
        CHECK(connection->get_subprotocol() == "protocol1, protocol2");
    }

    app.stop();
}

TEST_CASE("multithreaded_websockets_open_close", "[websocket]")
{
    static std::string http_message = 
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    CROW_LOG_INFO << "Setting up app!\n";
    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onaccept([&](const crow::request& req, void**) {
          CROW_LOG_INFO << "Accepted websocket with URL " << req.url;
          return true;
      })
      .onopen([&](websocket::connection&) {
          CROW_LOG_INFO << "Connected websocket";
      })
      .onmessage([&](websocket::connection&, const std::string&, bool) {})
      .onclose([&](websocket::connection& conn, const std::string&, uint16_t) {
          // There should just be one connection
          CHECK_FALSE(conn.get_remote_ip().empty());
          CROW_LOG_INFO << "Closing websocket";
      });

    app.validate();

    CROW_LOG_WARNING << "Starting app!\n";
    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45453).run_async();
    app.wait_for_server_start();
    CROW_LOG_WARNING << "App started!\n";
    asio::io_context ic;

    const auto thread_function = [&]()
    {
        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
        asio::ip::make_address(LOCALHOST_ADDRESS), 45453));

        CROW_LOG_WARNING << "Connected!\n";

        char buf[2048];

        //----------Handshake----------
        {
            std::fill_n(buf, 2048, 0);
            c.send(asio::buffer(http_message));

            c.receive(asio::buffer(buf, 2048));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        //----------Close websocket----------
        std::fill_n(buf, 2048, 0);
        // Close message with, len = 2, status code = 1000
        char close_message[5]("\x88\x02\x03\xE8");
        c.send(asio::buffer(close_message, 4));
        c.receive(asio::buffer(buf, 2048));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    };

    const auto multiple_run_thread_function = [&](const std::size_t count){
        for(std::size_t i = 0; i < count; ++i) {
            thread_function();
        }
    };

    constexpr std::size_t threads_count = 3;
    constexpr std::size_t thread_run = 10;

    std::vector<std::thread> threads;
    for(std::size_t i = 0; i < threads_count; ++i) {    
        threads.emplace_back(multiple_run_thread_function, thread_run);
    }
    for(std::thread& thread : threads) {
        thread.join();
    }

    CROW_LOG_WARNING << "Stopping app!\n";
    app.stop();
}

struct RejectUpgradeMW : crow::ILocalMiddleware
{
    struct context
    {};

    void before_handle(request& req, response& res, context&)
    {
        if (req.get_header_value("Authorization").empty())
        {
            res.code = 401;
            res.end();
        }
    }

    void after_handle(request&, response&, context&)
    {}
};

TEST_CASE("websocket_local_middleware", "[websocket]")
{
    static std::atomic<int> accepted{0};

    App<RejectUpgradeMW> app;

    Blueprint bp("bp");
    bp.CROW_MIDDLEWARES(app, RejectUpgradeMW);
    CROW_BP_ROUTE(bp, "/ws")
      .websocket<std::remove_reference<decltype(app)>::type>(&app)
      .onaccept([&](const crow::request&, void**) {
          accepted++;
          return true;
      });
    app.register_blueprint(bp);

    CROW_ROUTE(app, "/ws")
      .CROW_MIDDLEWARES(app, RejectUpgradeMW)
      .websocket<std::remove_reference<decltype(app)>::type>(&app)
      .onaccept([&](const crow::request&, void**) {
          accepted++;
          return true;
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45481).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    auto upgrade = [&](const std::string& url, const std::string& extra_headers) {
        std::string http_message = "GET " + url + " HTTP/1.1\r\n"
                                                  "Host: localhost\r\n"
                                                  "Connection: keep-alive, Upgrade\r\n"
                                                  "upgrade: websocket\r\n"
                                                  "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                                  "Sec-WebSocket-Version: 13\r\n" +
                                   extra_headers + "\r\n";

        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), 45481));
        c.send(asio::buffer(http_message));

        char buf[2048] = {};
        asio_error_code ec;
        c.read_some(asio::buffer(buf, sizeof(buf) - 1), ec);
        c.close();
        return std::string(buf).find("101 Switching Protocols") != std::string::npos;
    };

    // The local middleware rejects these requests, so the upgrade must not happen
    CHECK(!upgrade("/bp/ws", ""));
    CHECK(!upgrade("/ws", ""));
    CHECK(accepted == 0);

    // Requests the local middleware lets through are still upgraded
    CHECK(upgrade("/bp/ws", "Authorization: token\r\n"));
    CHECK(upgrade("/ws", "Authorization: token\r\n"));
    CHECK(accepted == 2);

    app.stop();
}

TEST_CASE("websocket_close_handler_called_once", "[websocket]")
{
    static std::string http_message =
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    std::atomic<int> close_count{0};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onmessage([&](websocket::connection& conn, const std::string&, bool) {
          // large enough that the write is still pending when the client resets
          conn.send_binary(std::string(16 * 1024 * 1024, 'x'));
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {
          ++close_count;
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(45481).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), 45481));
    c.set_option(asio::socket_base::receive_buffer_size(4096));

    char buf[2048];
    c.send(asio::buffer(http_message));
    c.receive(asio::buffer(buf, 2048));

    char text_message[2 + 5 + 1]("\x81\x05"
                                 "flood");
    c.send(asio::buffer(text_message, 7));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // abortive close: the pending read and the pending write both fail
    c.set_option(asio::socket_base::linger(true, 0));
    c.close();

    for (int i = 0; i < 500 && close_count == 0; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    CHECK(close_count == 1);

    app.stop();
} // websocket_close_handler_called_once

TEST_CASE("websocket_handler_exception", "[websocket]")
{
    static std::string http_message =
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    std::atomic<bool> throw_in_open{true};
    std::atomic<int> close_calls{0};
    std::atomic<uint16_t> last_status_code{0};
    std::string error_message;

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onopen([&](websocket::connection&) {
          if (throw_in_open)
              throw std::runtime_error("open failed");
      })
      .onmessage([&](websocket::connection&, const std::string& message, bool) {
          throw std::runtime_error("bad message: " + message);
      })
      .onerror([&](websocket::connection&, const std::string& message) {
          error_message = message;
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t status_code) {
          last_status_code = status_code;
          ++close_calls;
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    // Close frame with status code 1011 (unexpected condition)
    const std::string close_message("\x88\x02\x03\xF3", 4);
    char buf[2048];
    bool closed = false;

    //----------Exception in onopen----------
    {
        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));
        c.send(asio::buffer(http_message));

        // The handshake response is followed by a close frame, then the server drops the connection
        std::string received = read_until_closed(c, closed);
        CHECK(received.find("HTTP/1.1 101") == 0);
        CHECK(received.find(close_message) != std::string::npos);
        CHECK(closed);
        CHECK(close_calls == 1);
        CHECK(last_status_code == websocket::UnexpectedCondition);
        CHECK(error_message == "open failed");
    }

    throw_in_open = false;

    //----------Exception in onmessage----------
    {
        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));
        c.send(asio::buffer(http_message));
        c.receive(asio::buffer(buf, 2048));

        char text_message[2 + 5 + 1]("\x81\x05"
                                     "Hello");
        c.send(asio::buffer(text_message, 7));

        std::string received = read_until_closed(c, closed);
        CHECK(received == close_message);
        CHECK(closed);
        CHECK(close_calls == 2);
        CHECK(last_status_code == websocket::UnexpectedCondition);
        CHECK(error_message == "bad message: Hello");
    }

    app.stop();
}

TEST_CASE("websocket_remote_ip_after_unclean_close", "[websocket]")
{
    static std::string http_message =
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    std::atomic<int> close_calls{0};
    std::atomic<bool> remote_ip_threw{false};
    std::string remote_ip{"unset"};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onmessage([&](websocket::connection&, const std::string&, bool) {})
      .onclose([&](websocket::connection& conn, const std::string&, uint16_t) {
          try
          {
              remote_ip = conn.get_remote_ip();
          }
          catch (...)
          {
              remote_ip_threw = true;
          }
          ++close_calls;
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));

    char buf[2048];

    //----------Handshake----------
    {
        c.send(asio::buffer(http_message));
        c.receive(asio::buffer(buf, 2048));
    }

    // The client goes away without a close frame: the server closes its socket before calling onclose
    c.close();

    for (int i = 0; i < 100 && close_calls == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(close_calls == 1);
    CHECK_FALSE(remote_ip_threw);
    CHECK(remote_ip == LOCALHOST_ADDRESS);

    app.stop();
}

TEST_CASE("websocket_fragmented_message_out_of_sequence", "[websocket]")
{
    static std::string http_message =
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    std::atomic<int> message_calls{0};
    std::atomic<int> close_calls{0};
    std::atomic<uint16_t> last_status_code{0};

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onmessage([&](websocket::connection& conn, const std::string& message, bool) {
          ++message_calls;
          conn.send_text(message);
      })
      .onclose([&](websocket::connection&, const std::string&, uint16_t status_code) {
          last_status_code = status_code;
          ++close_calls;
      });

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    // Close frame with status code 1002 (protocol error)
    const std::string close_message("\x88\x02\x03\xEA", 4);
    char buf[2048];
    bool closed = false;

    //----------Continuation without a message----------
    {
        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));
        c.send(asio::buffer(http_message));
        c.receive(asio::buffer(buf, 2048));

        // A fragmented message is put back together
        std::fill_n(buf, 2048, 0);
        char first_fragment[2 + 3 + 1]("\x01\x03"
                                       "Hel");
        char last_fragment[2 + 2 + 1]("\x80\x02"
                                      "lo");
        c.send(asio::buffer(first_fragment, 5));
        c.send(asio::buffer(last_fragment, 4));
        c.receive(asio::buffer(buf, 2048));
        std::string checkstring(std::string(buf).substr(0, 7));
        CHECK(checkstring == "\x81\x05Hello");

        // Once it is complete, there is nothing left to continue
        char continuation_message[2 + 5 + 1]("\x80\x05"
                                             "Hello");
        c.send(asio::buffer(continuation_message, 7));

        std::string received = read_until_closed(c, closed);
        CHECK(received == close_message);
        CHECK(closed);
        CHECK(message_calls == 1);
        CHECK(close_calls == 1);
        CHECK(last_status_code == websocket::ProtocolError);
    }

    //----------New message before the last one ended----------
    {
        asio::ip::tcp::socket c(ic);
        c.connect(asio::ip::tcp::endpoint(
          asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));
        c.send(asio::buffer(http_message));
        c.receive(asio::buffer(buf, 2048));

        char first_fragment[2 + 3 + 1]("\x01\x03"
                                       "Hel");
        char text_message[2 + 5 + 1]("\x81\x05"
                                     "Hello");
        c.send(asio::buffer(first_fragment, 5));
        c.send(asio::buffer(text_message, 7));

        std::string received = read_until_closed(c, closed);
        CHECK(received == close_message);
        CHECK(closed);
        CHECK(message_calls == 1);
        CHECK(close_calls == 2);
        CHECK(last_status_code == websocket::ProtocolError);
    }

    app.stop();
}

TEST_CASE("websocket_userdata_without_onaccept", "[websocket]")
{
    static std::string http_message =
      "GET /ws HTTP/1.1\r\n"
      "Connection: keep-alive, Upgrade\r\n"
      "upgrade: websocket\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Host: localhost\r\n"
      "\r\n";

    std::atomic<bool> connected{false};
    void* userdata = &connected;

    SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onopen([&](websocket::connection& conn) {
          userdata = conn.userdata();
          connected = true;
      })
      .onmessage([&](websocket::connection&, const std::string&, bool) {})
      .onclose([&](websocket::connection&, const std::string&, uint16_t) {});

    app.validate();

    auto _ = app.bindaddr(LOCALHOST_ADDRESS).port(0).run_async();
    app.wait_for_server_start();
    asio::io_context ic;

    asio::ip::tcp::socket c(ic);
    c.connect(asio::ip::tcp::endpoint(
      asio::ip::make_address(LOCALHOST_ADDRESS), app.port()));

    char buf[2048];

    //----------Handshake----------
    {
        c.send(asio::buffer(http_message));
        c.receive(asio::buffer(buf, 2048));
        for (int i = 0; i < 100 && !connected; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Without an onaccept handler nothing sets the userdata, it must start out null
    CHECK(connected);
    CHECK(userdata == nullptr);

    c.close();
    app.stop();
}
