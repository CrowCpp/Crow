#include "crow.h"
#include "crow/file_body_sink.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>

int main()
{
    crow::SimpleApp app;
    app.max_body_size(64ull * 1024 * 1024);

    // PUT or POST the raw body; Crow writes it to disk as the bytes arrive.
    CROW_ROUTE(app, "/upload")
      .methods(crow::HTTPMethod::Put, crow::HTTPMethod::Post)
      .body_sink(crow::FileBodySink::factory("uploads")) // requires ./uploads to exist
      ([](const crow::request& req) {
          auto* file = crow::FileBodySink::from(req);
          if (!file)
          {
              // No incoming body (e.g. an empty PUT): the sink never opened.
              crow::json::wvalue reply;
              reply["bytes"] = 0;
              reply["preview"] = "";
              return crow::response(reply);
          }

          // Read only a small preview, not the whole upload - loading a
          // multi-GB file into a std::string here would be exactly the RAM
          // cost the body sink exists to avoid.
          std::error_code ec;
          const auto size = std::filesystem::file_size(file->path(), ec);

          std::ifstream in(file->path(), std::ios::binary);
          char raw[32] = {};
          in.read(raw, sizeof(raw));
          const auto read_count = static_cast<std::size_t>(in.gcount());

          // Crow's JSON writer only escapes quotes/backslash/ASCII control
          // characters; an arbitrary binary upload's raw bytes could still
          // produce invalid JSON (or unreadable output) as a "preview".
          // Replace anything outside printable ASCII with '.' instead.
          std::string preview(raw, read_count);
          std::replace_if(
            preview.begin(), preview.end(),
            [](unsigned char c) {
                return c < 0x20 || c > 0x7e;
            },
            '.');

          crow::json::wvalue reply;
          reply["bytes"] = ec ? 0 : size;
          reply["preview"] = preview;
          return crow::response(reply);
      });

    app.port(18080).multithreaded().run();
}
