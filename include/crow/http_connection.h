#pragma once

#ifdef CROW_USE_BOOST
#include <boost/asio.hpp>
#else
#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

#include "crow/http_parser_merged.h"
#include "crow/common.h"
#include "crow/compression.h"
#include "crow/http_response.h"
#include "crow/logging.h"
#include "crow/middleware.h"
#include "crow/middleware_context.h"
#include "crow/parser.h"
#include "crow/settings.h"
#include "crow/socket_adaptors.h"
#include "crow/task_timer.h"
#include "crow/utility.h"

namespace crow
{
#ifdef CROW_USE_BOOST
    namespace asio = boost::asio;
    using error_code = boost::system::error_code;
#else
    using error_code = asio::error_code;
#endif
    using tcp = asio::ip::tcp;

#ifdef CROW_ENABLE_DEBUG
    static std::atomic<int> connectionCount;
#endif

    /// An HTTP connection.
    template<typename Adaptor, typename Handler, typename... Middlewares>
    class Connection : public std::enable_shared_from_this<Connection<Adaptor, Handler, Middlewares...>>
    {
        friend struct crow::response;

    public:
        Connection(
          asio::io_context& io_context,
          Handler* handler,
          const std::string& server_name,
          std::tuple<Middlewares...>* middlewares,
          std::function<std::string()>& get_cached_date_str_f,
          detail::task_timer& task_timer,
          typename Adaptor::context* adaptor_ctx_,
          std::atomic<unsigned int>& queue_length):
          adaptor_(io_context, adaptor_ctx_),
          handler_(handler),
          parser_(this),
          req_(parser_.req),
          server_name_(server_name),
          middlewares_(middlewares),
          get_cached_date_str(get_cached_date_str_f),
          task_timer_(task_timer),
          res_stream_threshold_(handler->stream_threshold()),
          queue_length_(queue_length)
        {
            queue_length_++;
#ifdef CROW_ENABLE_DEBUG
            connectionCount++;
            CROW_LOG_DEBUG << "Connection (" << this << ") allocated, total: " << connectionCount;
#endif
        }

        ~Connection()
        {
            queue_length_--;
#ifdef CROW_ENABLE_DEBUG
            connectionCount--;
            CROW_LOG_DEBUG << "Connection (" << this << ") freed, total: " << connectionCount;
#endif
        }

        /// The TCP socket on top of which the connection is established.
        decltype(std::declval<Adaptor>().raw_socket())& socket()
        {
            return adaptor_.raw_socket();
        }

        void start()
        {
            auto self = this->shared_from_this();
            adaptor_.start([self](const error_code& ec) {
                if (!ec)
                {
                    self->start_deadline();
                    self->parser_.clear();

                    self->do_read();
                }
                else
                {
                    CROW_LOG_ERROR << "Could not start adaptor: " << ec.message();
                }
            });
        }

        void handle_url()
        {
            // A new request begins here (on_url may fire more than once for a URL split across reads).
            // Reset what the previous request on this keep-alive connection left behind before anything
            // can complete this one: a request completed early here or in handle_header() runs the after
            // handlers on ctx_. The response flags are reset here rather than in response::clear(), which
            // the 100-continue write in handle_header() calls in the middle of a request.
            ctx_ = detail::context<Middlewares...>();
            req_.middleware_context = static_cast<void*>(&ctx_);
            req_.middleware_container = static_cast<void*>(middlewares_);
            add_keep_alive_ = false;
            res.skip_body = false;
            res.manual_length_header = false;
#ifdef CROW_ENABLE_COMPRESSION
            res.compressed = true;
#endif

            routing_handle_result_ = handler_->handle_initial(req_, res);
            // handle_initial() now marks every unmatched result (404/405,
            // slash-redirect, unmatched HEAD/OPTIONS) with catch_all = true so
            // handle_header() still runs and the max_body_size cap applies to it.
            // The only case that still reaches this early-reject branch is
            // req_.method being outside HTTPMethod's valid range - routing.h's
            // "This most likely will never run" defensive fallback - kept here
            // rather than removed.
            if (!routing_handle_result_->rule_index && !routing_handle_result_->catch_all && (req_.method != HTTPMethod::Options || routing_handle_result_->method == HTTPMethod::InternalMethodCount))
            {
                parser_.done();
                need_to_call_after_handlers_ = true;
                complete_request();
            }
        }

        /// Apply `max_body_size` before 100-continue. Return 1 to skip the body (F_SKIPBODY).
        int handle_header()
        {
            payload_too_large_ = false;
            const uint64_t limit = handler_->effective_max_body_size(*routing_handle_result_);
            parser_.set_max_body_size(limit);

            // limit == UINT64_MAX means unlimited, so this never rejects in the default case.
            if (parser_.content_length != CROW_ULLONG_MAX &&
                limit != UINT64_MAX && parser_.content_length > limit)
            {
                payload_too_large_ = true;
                return 1;
            }

            // HTTP 1.1 Expect: 100-continue
            if (req_.http_ver_major == 1 && req_.http_ver_minor == 1 && get_header_value(req_.headers, "expect") == "100-continue")
            {
                continue_requested = true;
                buffers_.clear();
                static const std::string expect_100_continue = "HTTP/1.1 100 Continue\r\n\r\n";
                buffers_.emplace_back(expect_100_continue.data(), expect_100_continue.size());
                error_code ec = do_write_sync(buffers_);
                if (ec)
                {
                    CROW_LOG_ERROR << ec << " buffer write error happened while handling sending continuation buffer header";
                }
            }
            if (!routing_handle_result_->rule_index && !routing_handle_result_->catch_all && req_.method == HTTPMethod::Options)
            {
                parser_.done();
                need_to_call_after_handlers_ = true;
                complete_request();
            }
            return 0;
        }

        /// Mark the current request as rejected for exceeding max_body_size.
        /// This only sets the flag: handle()/complete_request() (and the
        /// response write) run later, from do_read() after
        /// http_parser_execute() has returned, so the write never blocks
        /// inside a parser callback.
        void mark_payload_too_large()
        {
            payload_too_large_ = true;
        }

        bool parser_should_abort() const
        {
            return payload_too_large_;
        }

        void handle()
        {
            // TODO(EDev): cancel_deadline_timer should be looked into, it might be a good idea to add it to handle_url() and then restart the timer once everything passes
            cancel_deadline_timer();
            bool is_invalid_request = false;
            add_keep_alive_ = false;

            req_.io_context = &adaptor_.get_io_context();
            req_.remote_ip_address = adaptor_.address();
            req_.remote_port = adaptor_.remote_port();
            add_keep_alive_ = req_.keep_alive;
            close_connection_ = req_.close_connection;

            if (payload_too_large_)
            {
                req_.body.clear();
                res = response(status::PAYLOAD_TOO_LARGE);
                // Explicit, rather than relying on response::operator=(&&) happening to
                // omit skip_body: a HEAD request must never get a body, even on 413.
                res.skip_body = (req_.method == HTTPMethod::Head);
                res.set_header("Connection", "close");
                res.end();
                close_connection_ = true;
                add_keep_alive_ = false;
                need_to_call_after_handlers_ = true;
                complete_request();
                return;
            }
            if (req_.check_version(1, 1)) // HTTP/1.1
            {
                if (!req_.headers.count("host"))
                {
                    is_invalid_request = true;
                    res = response(400);
                }
                else if (req_.upgrade && req_.method != HTTPMethod::Options)
                {
                    // h2 or h2c headers
                    if (req_.get_header_value("upgrade").find("h2")==0)
                    {
                        // TODO(ipkn): HTTP/2
                        // currently, ignore upgrade header
                    }
                    else
                    {

                        detail::middleware_call_helper<detail::middleware_call_criteria_only_global,
                                                       0, decltype(ctx_), decltype(*middlewares_)>({}, *middlewares_, req_, res, ctx_);
                        close_connection_ = true;
                        add_keep_alive_ = false;
                        if (res.is_completed())
                        {
                            CROW_LOG_INFO << "Request completed before websocket upgrade: " << req_.remote_ip_address << ":" << req_.remote_port << " " << this << " HTTP/" << (char)(req_.http_ver_major + '0') << "." << (char)(req_.http_ver_minor + '0') << ' ' << method_name(req_.method) << " " << req_.url;
                            complete_request();

                        }
                        else
                        {
                            // the global before_handle ran for this request, so its after_handle runs too
                            need_to_call_after_handlers_ = true;
                            handler_->handle_upgrade(req_, res, std::move(adaptor_));
                            if (res.is_completed() && adaptor_.is_open())
                            {
                                // the router answered the request itself (404, 405, redirect, exception): send it
                                complete_request();
                            }
                            else
                            {
                                // the connection now belongs to the websocket (even if it threw after taking
                                // it), no response is sent from here
                                call_after_handlers();
                            }
                        }
                        return;
                    }
                }
            }

            CROW_LOG_INFO << "Request: " << req_.remote_ip_address << ":" << req_.remote_port << " " << this << " HTTP/" << (char)(req_.http_ver_major + '0') << "." << (char)(req_.http_ver_minor + '0') << ' ' << method_name(req_.method) << " " << req_.url;


            need_to_call_after_handlers_ = false;
            if (!is_invalid_request)
            {
                res.complete_request_handler_ = nullptr;
                auto self = this->shared_from_this();
                res.is_alive_helper_ = [self]() -> bool {
                    return self->adaptor_.is_open();
                };

                detail::middleware_call_helper<detail::middleware_call_criteria_only_global,
                                               0, decltype(ctx_), decltype(*middlewares_)>({}, *middlewares_, req_, res, ctx_);

                if (!res.completed_)
                {
                    res.complete_request_handler_ = [self] {
                        self->complete_request();
                    };
                    need_to_call_after_handlers_ = true;
                    handler_->handle(req_, res, routing_handle_result_);
                }
                else
                {
                    complete_request();
                }
            }
            else
            {
                complete_request();
            }
        }

        /// Call the after handle middleware and send the write the response to the connection.
        void complete_request()
        {
            CROW_LOG_INFO << "Response: " << this << ' ' << req_.raw_url << ' ' << res.code << ' ' << close_connection_;
            res.is_alive_helper_ = nullptr;

            call_after_handlers();
#ifdef CROW_ENABLE_COMPRESSION
            if (!res.body.empty() && handler_->compression_used())
            {
                std::string accept_encoding = req_.get_header_value("Accept-Encoding");
                if (!accept_encoding.empty() && res.compressed)
                {
                    switch (handler_->compression_algorithm())
                    {
                        case compression::DEFLATE:
                            if (accept_encoding.find("deflate") != std::string::npos)
                            {
                                res.body = compression::compress_string(res.body, compression::algorithm::DEFLATE);
                                res.set_header("Content-Encoding", "deflate");
                            }
                            break;
                        case compression::GZIP:
                            if (accept_encoding.find("gzip") != std::string::npos)
                            {
                                res.body = compression::compress_string(res.body, compression::algorithm::GZIP);
                                res.set_header("Content-Encoding", "gzip");
                            }
                            break;
                        default:
                            break;
                    }
                }
            }
#endif

            prepare_buffers();

            if (res.is_static_type())
            {
                do_write_static();
            }
            else
            {
                do_write_general();
            }
        }

    private:
        /// Call the after handle of the global middlewares, once per request.
        void call_after_handlers()
        {
            if (need_to_call_after_handlers_)
            {
                need_to_call_after_handlers_ = false;

                // call all after_handler of middlewares
                detail::after_handlers_call_helper<
                  detail::middleware_call_criteria_only_global,
                  (static_cast<int>(sizeof...(Middlewares)) - 1),
                  decltype(ctx_),
                  decltype(*middlewares_)>({}, *middlewares_, ctx_, req_, res);
            }
        }

        void prepare_buffers()
        {
            res.complete_request_handler_ = nullptr;
            res.is_alive_helper_ = nullptr;

            if (!adaptor_.is_open())
            {
                //CROW_LOG_DEBUG << this << " delete (socket is closed) " << is_reading << ' ' << is_writing;
                //delete this;
                return;
            }
            res.write_header_into_buffer(buffers_, content_length_, add_keep_alive_, server_name_);
        }

        void do_write_static()
        {
            asio::write(adaptor_.socket(), buffers_);

            // responses to HEAD requests carry no message body (RFC 9112 6.3)
            if (res.file_info.statResult == 0 && !res.skip_body)
            {
                std::ifstream is(res.file_info.path.c_str(), std::ios::in | std::ios::binary);
                std::vector<asio::const_buffer> buffers{1};
                char buf[16384];
                is.read(buf, sizeof(buf));
                while (is.gcount() > 0)
                {
                    buffers[0] = asio::buffer(buf, is.gcount());
                    error_code ec = do_write_sync(buffers);
                    if (ec) {
                        CROW_LOG_ERROR << ec << " - buffer write error happened while sending content of file "
                                       << res.file_info.path << ". Writing stopped premature.";
                        break;
                    }
                    is.read(buf, sizeof(buf));
                }
            }
            // A 413 response leaves the read side open for do_read()'s
            // linger_close() to drain instead of closing here, so a peer still
            // mid-upload isn't RST'd before it reads the response.
            if (close_connection_ && !payload_too_large_)
            {
                adaptor_.shutdown_readwrite();
                adaptor_.close();
                CROW_LOG_DEBUG << this << " from write (static)";
            }

            res.end();
            res.clear();
            buffers_.clear();
            // See the matching comment in do_write_sync(): a 413'd connection is
            // never reused for another request, so there's no parser state left
            // to reset.
            if (!payload_too_large_)
            {
                parser_.clear();
            }
        }

        void do_write_general()
        {
            error_code ec;
            if (res.body.length() < res_stream_threshold_)
            {
                res_body_copy_.swap(res.body);
                buffers_.emplace_back(res_body_copy_.data(), res_body_copy_.size());

                ec = do_write_sync(buffers_);
                if (ec) {
                    CROW_LOG_ERROR << ec << " - buffer write error happened while sending response. Writing stopped premature.";
                }
                if (need_to_start_read_after_complete_)
                {
                    need_to_start_read_after_complete_ = false;
                    start_deadline();
                    do_read();
                }
            }
            else
            {
                asio::write(adaptor_.socket(), buffers_,ec); // Write the response start / headers
                if (ec) {
                    CROW_LOG_ERROR << ec << "- buffer write error happened while sending response start / headers. Writing stopped premature.";
                }
                cancel_deadline_timer();
                if (res.body.length() > 0)
                {
                    std::vector<asio::const_buffer> buffers{1};
                    const uint8_t* data = reinterpret_cast<const uint8_t*>(res.body.data());
                    size_t length = res.body.length();
                    for (size_t transferred = 0; transferred < length;)
                    {
                        size_t to_transfer = CROW_MIN(16384UL, length - transferred);
                        buffers[0] = asio::const_buffer(data + transferred, to_transfer);
                        ec = do_write_sync(buffers);
                        if (ec) {
                            CROW_LOG_ERROR << ec << " - " << transferred << " - buffer write error happened while sending response. Writing stopped premature.";
                            break;
                        }
                        transferred += to_transfer;
                    }
                }
                // See the matching comment in do_write_static(): leave the
                // close to do_read()'s linger_close() on a 413.
                if (close_connection_ && !payload_too_large_)
                {
                    adaptor_.shutdown_readwrite();
                    adaptor_.close();
                    CROW_LOG_DEBUG << this << " from write (res_stream)";
                }

                res.end();
                res.clear();
                buffers_.clear();
                // See do_write_sync(): a 413'd connection is never reused, so
                // there's no parser state left to reset.
                if (!payload_too_large_)
                {
                    parser_.clear();
                }
            }
        }

        void do_read()
        {
            auto self = this->shared_from_this();
            adaptor_.socket().async_read_some(
              asio::buffer(buffer_),
              [self](const error_code& ec, std::size_t bytes_transferred) {
                  bool error_while_reading = true;
                  if (!ec)
                  {
                      bool ret = self->parser_.feed(self->buffer_.data(), bytes_transferred);
                      if (ret && self->adaptor_.is_open())
                      {
                          error_while_reading = false;
                      }
                  }

                  if (error_while_reading)
                  {
                      self->cancel_deadline_timer();
                      self->parser_.done();
                      CROW_LOG_DEBUG << self << " from read(1) with description: \"" << http_errno_description(static_cast<http_errno>(self->parser_.http_errno)) << '\"';
                      if (self->payload_too_large_)
                      {
                          // Only now that http_parser_execute() has returned do we
                          // write the rejection response - never from inside the
                          // on_body/on_headers_complete callback that detected the
                          // overflow, so the write can't block an io thread while
                          // the parser is mid-callback.
                          self->handle();
                          // The rejection response is now written; shut down the
                          // write side and drain whatever the client still sends
                          // instead of closing on unread bytes, which can RST a peer
                          // that is still mid-upload before it reads the response.
                          self->linger_close();
                      }
                      else
                      {
                          self->adaptor_.shutdown_read();
                          self->adaptor_.close();
                      }
                  }
                  else if (self->close_connection_)
                  {
                      self->cancel_deadline_timer();
                      self->parser_.done();
                      // adaptor will close after write
                  }
                  else if (!self->need_to_call_after_handlers_)
                  {
                      self->start_deadline();
                      self->do_read();
                  }
                  else
                  {
                      // res will be completed later by user
                      self->need_to_start_read_after_complete_ = true;
                  }
              });
        }

        /// Shut down the write side (FIN, not RST) after a rejection response and
        /// discard whatever the client still sends, instead of closing on unread
        /// bytes. Bounded by the same deadline timer a slow client already gets.
        void linger_close()
        {
            adaptor_.shutdown_write();
            start_deadline();
            do_linger_read();
        }

        // Discards whatever bytes come in (the count doesn't matter - this is
        // draining, not parsing) and keeps re-reading until the peer closes,
        // errors, or the deadline timer set by linger_close() fires. Reads
        // into its own small buffer rather than the parser's buffer_: parsing
        // has already aborted by the time this runs, so reusing buffer_ would
        // be safe too, but a dedicated buffer avoids relying on that.
        void do_linger_read()
        {
            auto self = this->shared_from_this();
            adaptor_.socket().async_read_some(
              asio::buffer(linger_buffer_),
              [self](const error_code& ec, std::size_t bytes_transferred) {
                  // A peer that finishes uploading and shuts down its send
                  // side (FIN) makes async_read_some() complete with
                  // bytes_transferred == 0 and ec cleared, not with an error
                  // - asio only reports EOF this way for the raw, single-shot
                  // async_read_some (unlike the composed asio::async_read).
                  // Without the bytes_transferred check, that 0-byte
                  // completion would re-enter do_linger_read() and spin on
                  // further 0-byte completions until the deadline timer
                  // fires, busy-looping one io thread for up to 5 s.
                  if (!ec && bytes_transferred > 0 && self->adaptor_.is_open())
                  {
                      self->do_linger_read();
                  }
                  else
                  {
                      self->cancel_deadline_timer();
                      self->adaptor_.close();
                  }
              });
        }

        inline error_code do_write_sync(std::vector<asio::const_buffer>& buffers)
        {
            error_code ec;
            asio::write(adaptor_.socket(), buffers, ec);
            if (ec)
            {
                // CROW_LOG_ERROR << ec << " - happened while sending buffers";
                CROW_LOG_DEBUG << this << " from write (sync)(2)";
            }

            this->res_body_copy_.clear();
            if (this->continue_requested)
            {
                // This write is the interim "100 Continue" line, not the final
                // response: handle_initial()/handle_header() may already have
                // recorded a deferred 404/405 in res (catch_all = true, no
                // res.end() yet) for an unmatched route, which must survive
                // until the real final write. Clearing res here would silently
                // downgrade that deferred rejection back to the default 200 -
                // guarding on res.code instead (e.g. "only clear if code==200")
                // is not equivalent: a legitimate non-100-continue final
                // response can carry any non-200 code, and skipping its clear
                // would leak that response's headers/body/code into the next
                // request on the same keep-alive connection.
                this->continue_requested = false;
            }
            else
            {
                this->res.clear();
                if (!this->payload_too_large_)
                {
                    this->parser_.clear();
                }
                // else: this response is the 413 itself. The connection is
                // always closed afterwards (never reused for another
                // request), so there is no keep-alive state left to reset;
                // skip the clear.
            }

            return ec;
        }

        void cancel_deadline_timer()
        {
            CROW_LOG_DEBUG << this << " timer cancelled: " << &task_timer_ << ' ' << task_id_;
            task_timer_.cancel(task_id_);
        }

        void start_deadline(/*int timeout = 5*/)
        {
            cancel_deadline_timer();

            auto self = this->shared_from_this();
            task_id_ = task_timer_.schedule([self] {
                if (!self->adaptor_.is_open())
                {
                    return;
                }
                self->adaptor_.shutdown_readwrite();
                self->adaptor_.close();
            });
            CROW_LOG_DEBUG << this << " timer added: " << &task_timer_ << ' ' << task_id_;
        }

    private:
        Adaptor adaptor_;
        Handler* handler_;

        std::array<char, 4096> buffer_;
        // Separate from buffer_ so do_linger_read() never shares storage with
        // the parser's in-flight read, even though the two are never active
        // at the same time. Sized the same as buffer_ (rather than a smaller
        // size) so draining a large in-flight body doesn't need so many
        // async_read_some round trips that a slow peer can outlast the 5 s
        // linger deadline before the drain finishes.
        std::array<char, 4096> linger_buffer_;

        HTTPParser<Connection> parser_;
        std::unique_ptr<routing_handle_result> routing_handle_result_;
        request& req_;
        response res;

        bool close_connection_ = false;

        const std::string& server_name_;
        std::vector<asio::const_buffer> buffers_;

        std::string content_length_;
        std::string date_str_;
        std::string res_body_copy_;

        detail::task_timer::identifier_type task_id_{};

        bool continue_requested{};
        bool need_to_call_after_handlers_{};
        bool need_to_start_read_after_complete_{};
        bool add_keep_alive_{};
        bool payload_too_large_{false};

        std::tuple<Middlewares...>* middlewares_;
        detail::context<Middlewares...> ctx_;

        std::function<std::string()>& get_cached_date_str;
        detail::task_timer& task_timer_;

        size_t res_stream_threshold_;

        std::atomic<unsigned int>& queue_length_;
    };

} // namespace crow
