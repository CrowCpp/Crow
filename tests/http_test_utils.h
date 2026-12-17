#pragma once

// Shared helpers for tests that drive a running Crow server over a raw
// socket. Free functions are `inline` because this header is included by
// more than one translation unit linked into the same `unittest` binary.
//
// The including .cpp must make `asio` and `asio_error_code` visible before
// including this header, matching the CROW_USE_BOOST switch already in
// effect for the rest of that file.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>

#include "catch2/catch_all.hpp"

namespace crow_test_utils
{
    inline constexpr const char* kLocalhostAddress = "127.0.0.1";

    // Finds the final (non-1xx) status line, skipping any interim 1xx lines
    // (e.g. "100 Continue") that may precede it. Returns npos if the data
    // seen so far doesn't yet contain one.
    inline std::size_t find_final_status_line(const std::string& data)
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

    inline bool response_complete(const std::string& data)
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

    inline int status_of(const std::string& response)
    {
        const auto status_line = find_final_status_line(response);
        if (status_line == std::string::npos)
            return 0;
        return std::atoi(response.c_str() + status_line + 9);
    }

    class TestClient
    {
    public:
        TestClient(uint16_t port):
          socket_(io_context_)
        {
            socket_.connect(asio::ip::tcp::endpoint(asio::ip::make_address(kLocalhostAddress), port));
            // Keep the kernel send buffer small so a large blocking write
            // cannot finish from local buffering alone; it has to wait for
            // the server to keep draining. This keeps the test independent
            // of the host's tcp_wmem autotuning.
            socket_.set_option(asio::socket_base::send_buffer_size(4096));
        }

        void send(const std::string& data)
        {
            asio::write(socket_, asio::buffer(data));
        }

        std::string receive()
        {
            return read_response(false);
        }

        // For responses whose Content-Length describes the body a GET would
        // return (HEAD), response_complete() would wait for bytes that never
        // arrive; stop at the end of the headers instead.
        std::string receive_headers()
        {
            return read_response(true);
        }

    private:
        // read_some() must not block past the deadline, so the socket is
        // non-blocking while a response is read and restored afterwards for
        // callers that send another request on the same socket.
        class NonBlockingSocket
        {
        public:
            explicit NonBlockingSocket(asio::ip::tcp::socket& socket):
              socket_(socket)
            {
                socket_.non_blocking(true);
            }

            ~NonBlockingSocket()
            {
                asio_error_code ec;
                socket_.non_blocking(false, ec);
            }

            NonBlockingSocket(const NonBlockingSocket&) = delete;
            NonBlockingSocket& operator=(const NonBlockingSocket&) = delete;

        private:
            asio::ip::tcp::socket& socket_;
        };

        std::string read_response(bool headers_only)
        {
            std::string response;
            std::array<char, 65536> buffer{};
            // Must exceed the server's 5 s linger-drain bound (timeout_{5},
            // app.h) with real margin: a client deadline equal to the
            // server's own bound is a boundary tie that flakes under load.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            NonBlockingSocket non_blocking(socket_);
            while (headers_only ? response.find("\r\n\r\n") == std::string::npos : !response_complete(response))
            {
                if (std::chrono::steady_clock::now() >= deadline)
                    FAIL("timed out after 8 s waiting for the server response");
                asio_error_code ec;
                const auto n = socket_.read_some(asio::buffer(buffer), ec);
                if (ec == asio::error::would_block || ec == asio::error::try_again)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    continue;
                }
                if (ec)
                    break;
                response.append(buffer.data(), n);
            }
            return response;
        }

        asio::io_context io_context_{};
        asio::ip::tcp::socket socket_;
    };
} // namespace crow_test_utils