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
#include <fstream>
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

    // The body of the last non-interim response in `response`.
    inline std::string http_body(const std::string& response)
    {
        auto search_from = std::size_t{0};
        while (true)
        {
            const auto status_line = response.find("HTTP/1.1 ", search_from);
            if (status_line == std::string::npos)
                return {};
            const auto code = std::atoi(response.c_str() + status_line + 9);
            const auto header_end = response.find("\r\n\r\n", status_line);
            if (header_end == std::string::npos)
                return {};
            if (code >= 100 && code < 200)
            {
                search_from = header_end + 4;
                continue;
            }
            return response.substr(header_end + 4);
        }
    }

    // A payload/response-body size guaranteed to exceed this host's TCP
    // send-buffer ceiling, for tests that need a blocking write to genuinely
    // wait on the peer draining the socket rather than completing into the
    // kernel's send buffer regardless of drain behavior. A fixed constant
    // isn't safe here: default net.ipv4.tcp_wmem maxima vary widely across
    // distros/CI hosts (a few MiB up to 100+ MiB), so derive it from
    // /proc/sys/net/ipv4/tcp_wmem's max column (2x, for headroom) instead;
    // fall back to a conservative fixed size where that file isn't readable
    // (non-Linux hosts). Computed once and cached: every caller wants the
    // same value, and re-reading the file per test case is wasted work.
    inline std::size_t drain_test_payload_size()
    {
        static const std::size_t size = [] {
            constexpr std::size_t fallback = 64 * 1024 * 1024;
            std::ifstream f("/proc/sys/net/ipv4/tcp_wmem");
            std::size_t lo = 0, def = 0, max = 0;
            if (f && (f >> lo >> def >> max) && max > 0)
                return max * 2;
            return fallback;
        }();
        return size;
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

        void send(const char* data, std::size_t size)
        {
            asio::write(socket_, asio::buffer(data, size));
        }

        // Sends a FIN (not a RST): the peer sees a clean EOF on its next
        // read from this socket, but this socket can still read whatever
        // the peer sends back.
        void shutdown_send()
        {
            socket_.shutdown(asio::ip::tcp::socket::shutdown_send);
        }

        // Bytes already sitting in this socket's kernel receive buffer,
        // without consuming them - lets a caller confirm a transfer is
        // still genuinely in flight (nothing unread beyond what it meant to
        // read) instead of just assuming so after a fixed sleep.
        std::size_t available()
        {
            return socket_.available();
        }

        // Reads exactly `size` more bytes into an internal buffer without
        // waiting for the response to complete. Used to pause a client
        // mid-response and observe server-side state while it is still
        // streaming. Throws on error/timeout, like the underlying throwing
        // asio::read() - use the ec-overload below in a polling loop that
        // already has its own deadline, so a hang fails as a clear
        // assertion instead of a raw exception from the 2s SO_RCVTIMEO.
        std::string read_some(std::size_t size)
        {
            std::string out(size, '\0');
            asio::read(socket_, asio::buffer(out));
            return out;
        }

        // Same as above, but reports failure (including the SO_RCVTIMEO
        // expiring) through `ec` instead of throwing.
        std::string read_some(std::size_t size, asio_error_code& ec)
        {
            std::string out(size, '\0');
            asio::read(socket_, asio::buffer(out), ec);
            return out;
        }

        // Collects whatever bytes show up within `budget`, to check for a
        // second response wrongly sent after a first one is already complete.
        std::string read_leftover(std::chrono::milliseconds budget)
        {
            std::string leftover;
            std::array<char, 65536> buffer{};
            socket_.non_blocking(true);
            const auto deadline = std::chrono::steady_clock::now() + budget;
            while (std::chrono::steady_clock::now() < deadline)
            {
                asio_error_code ec;
                const auto n = socket_.read_some(asio::buffer(buffer), ec);
                if (!ec && n > 0)
                    leftover.append(buffer.data(), n);
                else
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            // Restore blocking mode: receive()/read_some() on this same
            // client afterward expect a blocking read_some() (they treat any
            // error, including would_block, as "connection done").
            socket_.non_blocking(false);
            return leftover;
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