#pragma once

#include <cstddef>
#include <functional>
#include <memory>

namespace crow
{
    struct request;

    /// Destination for request body bytes as they arrive from the parser.
    ///
    /// The factory below runs on the connection's io thread at headers-complete,
    /// before the `Host` check, before middleware, and before `100 Continue`.
    /// `write()` is then called as body bytes arrive - which can be after an
    /// interim `100 Continue` has already been sent - and `finish()` runs once
    /// the full body has arrived. A thrown exception or a `false` return from
    /// either is a 500; the connection lingers (shuts down the write side and
    /// drains whatever the client still sends, rather than closing on unread
    /// bytes) and the route handler never runs. If `finish()` was never
    /// called, the body did not arrive in full (client disconnect, over-limit
    /// body, or a write failure).
    ///
    /// `write()` and `finish()`, like the factory, run on the connection's io
    /// thread - a slow or blocking implementation (network I/O, a stalled
    /// disk) stalls every other connection multiplexed on that thread. Keep
    /// both fast and non-blocking; `FileBodySink` does a single buffered
    /// `write()`/`WriteFile()` call per invocation.
    ///
    /// An implementation that owns an external resource (e.g. a file) should
    /// define its own explicit retention convention for it - by default a
    /// sink tied to `request::body_sink`'s lifetime should release/clean up
    /// that resource when destroyed, and offer a way for the handler to opt
    /// out (see `FileBodySink::keep()` in `file_body_sink.h`) when it wants to
    /// use the resource after the request completes.
    struct BodySink
    {
        virtual ~BodySink() = default;
        virtual bool write(const char* data, std::size_t length) = 0;
        virtual bool finish() = 0;
    };

    /// `req` carries method, url, headers and `remote_ip_address` (set before the
    /// factory runs); `req.body` and `req.body_sink` are not yet populated.
    /// Returning `nullptr` keeps the body in `req.body` instead of diverting it.
    /// Runs synchronously on the connection's io thread (see above) - it must be
    /// fast and non-blocking, since it stalls every connection multiplexed on
    /// that thread until it returns.
    using BodySinkFactory = std::function<std::unique_ptr<BodySink>(const request&)>;
} // namespace crow
