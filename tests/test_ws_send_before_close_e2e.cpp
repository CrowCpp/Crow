#include <cstdint>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#define CROW_ENABLE_DEBUG
#define CROW_LOG_LEVEL 0
#include "crow.h"

#include "catch2/catch_all.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#ifdef _WIN32
#define ssize_t SSIZE_T
#endif

namespace
{
// Not a close(fd) macro as in the other tests: the handler below calls conn.close(msg, code).
void close_socket(int fd)
{
#ifdef _WIN32
    ::closesocket(fd);
#else
    ::close(fd);
#endif
}

constexpr int PORT = 41816;

int connect_websocket()
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(PORT);
    ::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);

    timeval timeout{3, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));

    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
    {
        close_socket(fd);
        return -1;
    }

    const std::string request =
      "GET /ws HTTP/1.1\r\n"
      "Host: 127.0.0.1\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n\r\n";
    ::send(fd, request.data(), request.size(), 0);

    std::string response;
    char buffer[1024];
    while (response.find("\r\n\r\n") == std::string::npos)
    {
        const ssize_t count = ::recv(fd, buffer, sizeof(buffer), 0);
        if (count <= 0)
        {
            close_socket(fd);
            return -1;
        }
        response.append(buffer, static_cast<std::size_t>(count));
    }

    if (response.find("101 Switching Protocols") == std::string::npos)
    {
        close_socket(fd);
        return -1;
    }
    return fd;
}

// Read every byte the server sends until it closes the connection, and return
// the opcode and payload of each frame in order.
std::vector<std::pair<std::uint8_t, std::string>> read_frames(int fd)
{
    std::string data;
    char buffer[512];
    for (;;)
    {
        const ssize_t count = ::recv(fd, buffer, sizeof(buffer), 0);
        if (count <= 0)
            break;
        data.append(buffer, static_cast<std::size_t>(count));
    }

    std::vector<std::pair<std::uint8_t, std::string>> frames;
    std::size_t pos = 0;
    while (data.size() - pos >= 2)
    {
        const std::uint8_t opcode = static_cast<std::uint8_t>(data[pos]) & 0x0f;
        const std::size_t length = static_cast<std::uint8_t>(data[pos + 1]) & 0x7f;
        if (length > 125 || data.size() - pos < 2 + length)
            break;
        frames.emplace_back(opcode, data.substr(pos + 2, length));
        pos += 2 + length;
    }
    return frames;
}
} // namespace

// A message sent right before close() must reach the client before the Close
// frame (#1098). close() used to run at once while send_text() was queued, so
// the Close frame went out first and the message was lost.
TEST_CASE("test_ws_send_before_close_e2e")
{
    crow::SimpleApp app;

    CROW_WEBSOCKET_ROUTE(app, "/ws")
      .onopen([](crow::websocket::connection& conn) {
          conn.send_text("Error with query params");
          conn.close("error", crow::websocket::PolicyViolated);
      })
      .onmessage([](crow::websocket::connection&, const std::string&, bool) {});

    app.loglevel(crow::LogLevel::Critical);
    auto future = app.bindaddr("127.0.0.1").port(PORT).run_async();
    std::this_thread::sleep_for(std::chrono::milliseconds(700));

    const int fd = connect_websocket();
    CHECK(fd >= 0);

    const auto frames = read_frames(fd);
    close_socket(fd);

    REQUIRE(frames.size() == 2);
    CHECK(frames[0].first == 0x1);
    CHECK(frames[0].second == "Error with query params");
    CHECK(frames[1].first == 0x8);
    CHECK(frames[1].second.substr(2) == "error");

    app.stop();
    future.wait();
}
