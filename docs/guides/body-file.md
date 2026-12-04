<span class="tag">[:octicons-feed-tag-16: master](https://github.com/CrowCpp/Crow)</span>

By default Crow stores a request body in `req.body` (`std::string`). That is
the right default for JSON and form fields, but a large upload then occupies
the same amount of RAM as the file.

A route can divert body bytes **while they arrive** to a sink instead, via
`#!cpp .body_sink(factory)`. The built-in sink is a unique file
(`crow::FileBodySink`, included in the amalgamated header and opt-in for
modular builds — see below); you can also supply
your own (flash, SD, a bounded buffer) when there is no writable filesystem.

The handler still runs only after the full body has been received. The sink
is created (the factory runs) synchronously on the connection's io thread at
headers-complete, before the `Host` header check, before middleware, and
before `100 Continue` - so the factory must be fast and non-blocking (no slow
allocations, no blocking I/O beyond a quick `open()`-style call), since it
runs on the same thread serving other connections. `write()` is then called
as body bytes arrive - which
can be after an interim `100 Continue` has already been sent - and `finish()`
runs once the full body has arrived. A sink that throws, or returns `false`
from `write()`/`finish()`, ends the request as a 500 (draining the rest of
the connection the same way an over-limit request does — see below); the
route handler never runs.

This is the request-side counterpart of returning a file with
`response.set_static_file_info()`: the payload is never held as one string.

Size limits are `app.max_body_size()` / `.max_body_size()` — see
[Request body size](app.md#request-body-size). Over-limit requests are 413;
the connection drains and discards whatever the client still sends rather
than closing on unread bytes (see [Request body size](app.md#request-body-size)
for why), and nothing the sink wrote is kept. The default is unlimited,
which for a sink route means an unbounded upload can fill the target
disk/filesystem; set a cap on any route that sinks to a file.

## File convenience

```cpp
#include "crow.h"
#include "crow/file_body_sink.h" // opt-in: not pulled in by crow.h

crow::SimpleApp app;
app.max_body_size(64ull * 1024 * 1024);

CROW_ROUTE(app, "/upload")
  .methods(crow::HTTPMethod::Put, crow::HTTPMethod::Post)
  .body_sink(crow::FileBodySink::factory("uploads")) // empty: system temp directory
  ([](const crow::request& req) {
      auto* file = crow::FileBodySink::from(req);
      if (!file)
          return crow::response(200); // e.g. an empty PUT: see "Empty bodies" below
      // req.body is empty; the bytes are in file->path()
      std::ifstream in(file->path(), std::ios::binary);
      // ...
      return crow::response(200);
  });
```

`crow::body_file(rule, directory)` is a shorthand for
`rule.body_sink(crow::FileBodySink::factory(directory))` - the line above
could equally be written
`crow::body_file(CROW_ROUTE(app, "/upload").methods(...), "uploads")(...)`.
It's a free function rather than a `.body_file(...)` route method so that
`crow/file_body_sink.h` can stay opt-in (`routing.h` never has to name
`FileBodySink`).

`crow::FileBodySink::factory(directory)` resolves `directory` to an absolute
path once, at the point you call it, and throws
`std::filesystem::filesystem_error` if it does not already exist — Crow does
not create it for you, and does not fail silently. Crow always generates a
unique file name (POSIX: a retried `open(O_CREAT | O_EXCL)`; Windows: a
retried `CREATE_NEW`), so concurrent requests never share a path. The
descriptor is kept open until the body is complete; the handler then reads
`file->path()`.

The file is deleted when the last `crow::request` copy that reached the
handler is destroyed — normally right after the response has been fully
sent. Call `file->keep()` if the application will use the file after that
(for example after renaming it into place); the destructor then only closes
the descriptor.

A client that disconnects before the body is complete never reaches the
handler; the partial file is removed. Bodyless GET/HEAD (and
`Content-Length: 0`) do not create a file — `crow::FileBodySink::from(req)`
returns `nullptr` because no sink was created.

This cleanup runs during normal process teardown only. If the server
process itself dies mid-upload (killed, OOM, power loss) the partial
`crow-body-*` file is never unlinked and is left behind in the target
directory. Applications that use `body_sink` in production should account
for this operationally — e.g. a periodic job that removes `crow-body-*`
files older than some age from the upload directory.

`crow::FileBodySink::from()` requires the route to be configured with
`crow::FileBodySink::factory(...)`. It casts `req.body_sink` with no runtime
check, so calling it on a route that used a different sink is undefined
behavior — use `req.body_sink` as `crow::BodySink*` there instead. The header
stays opt-in for modular builds because it pulls in `<filesystem>` and the
operating system's file API; `crow_all.h` includes it. A build that avoids
`<filesystem>` can use `crow::BodySink` directly and not include
`crow/file_body_sink.h`.

## Custom sink

```cpp
struct FlashSink : crow::BodySink {
    bool write(const char* data, std::size_t length) override;
    bool finish() override;
};

CROW_ROUTE(app, "/upload")
  .methods(crow::HTTPMethod::Post)
  .body_sink([](const crow::request& req) -> std::unique_ptr<crow::BodySink> {
      return std::make_unique<FlashSink>(req);
  })
  ([](const crow::request&) {
      return crow::response(200);
  });
```

The factory runs once per request, after headers and before the body; `req`
carries the method, url, headers and `remote_ip_address` (already set, so a
factory can apply a per-peer policy), but not `body` or `body_sink` yet.
Returning `nullptr` from the factory means "no sink for this request" — the
body goes to `req.body` as usual, it is not an error. Throwing from the
factory, or from `write()`/`finish()`, is a 500.

The factory, `write()`, and `finish()` all run on the connection's io
thread — the same thread that services every other connection multiplexed
on it. A sink that blocks (a slow disk, a network call) stalls all of them
for as long as it runs; keep every one of the three fast and non-blocking.
If a sink genuinely needs slow I/O, hand the bytes to a queue/worker thread
from `write()` and return promptly instead of doing the slow work inline.

Calling `.body_sink(...)` again on the same route replaces the factory
(last-call-wins).

## Empty bodies

A `.body_sink(...)` route only opens a sink when a body is actually coming
(`Content-Length` > 0, or chunked framing); a bodyless request never calls
the factory, so `req.body_sink` (and `crow::FileBodySink::from(req)`) is
`nullptr`. Handle that case explicitly — see the example above. Note that an
empty **chunked** body (`0\r\n\r\n`) still counts as "a body is coming" and
does open the sink (into an empty file, for the built-in one), unlike
`Content-Length: 0`.

## What this is not

`.body_sink(...)` stores the **raw** request body. `multipart/form-data` is
parsed from `req.body` by `crow::multipart::message`; a route with a sink
diverts every body regardless of `Content-Type`, so `req.body` is empty and
`crow::multipart::message` cannot be used on it. Saving individual multipart
parts as they arrive is a separate feature.

The route handler is not invoked per chunk. Incremental processing belongs in
`BodySink::write`.
