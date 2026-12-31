#include "catch2/catch_all.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>

#include "crow.h"

using namespace crow;

TEST_CASE("custom_content_types")
{
    // standard behaviour: content type is a key of mime_types
    CHECK("text/html" == response("html", "").get_header_value("Content-Type"));
    CHECK("image/jpeg" == response("jpg", "").get_header_value("Content-Type"));
    CHECK("video/mpeg" == response("mpg", "").get_header_value("Content-Type"));

    // content type is already a valid mime type
    CHECK("text/csv" == response("text/csv", "").get_header_value("Content-Type"));
    CHECK("application/xhtml+xml" == response("application/xhtml+xml", "").get_header_value("Content-Type"));
    CHECK("font/custom;parameters=ok" == response("font/custom;parameters=ok", "").get_header_value("Content-Type"));

    // content type looks like a mime type, but is invalid
    // note: RFC6838 only allows a limited set of parent types:
    // https://datatracker.ietf.org/doc/html/rfc6838#section-4.2.7
    //
    // These types are: application, audio, font, example, image, message,
    //                  model, multipart, text, video

    CHECK("text/plain" == response("custom/type", "").get_header_value("Content-Type"));

    // content type does not look like a mime type.
    CHECK("text/plain" == response("notarealextension", "").get_header_value("Content-Type"));
    CHECK("text/plain" == response("image/", "").get_header_value("Content-Type"));
    CHECK("text/plain" == response("/json", "").get_header_value("Content-Type"));

    // extensions and mime types are case-insensitive
    CHECK("image/png" == response("PNG", "").get_header_value("Content-Type"));
    CHECK("image/jpeg" == response("Jpg", "").get_header_value("Content-Type"));
    CHECK("Image/PNG" == response("Image/PNG", "").get_header_value("Content-Type"));
    CHECK("TEXT/CSV" == response("TEXT/CSV", "").get_header_value("Content-Type"));

} // custom_content_types

TEST_CASE("static_file_content_type")
{
    // an upper-case extension still maps to its mime type
    {
        std::ofstream file("crow_test_photo.PNG");
        file << "fake";
    }
    response res;
    res.set_static_file_info_unsafe("crow_test_photo.PNG");
    CHECK(200 == res.code);
    CHECK("image/png" == res.get_header_value("Content-Type"));
    std::remove("crow_test_photo.PNG");

    // a dot in a directory name is not a file extension
    std::filesystem::create_directories("crow_test_dir.png");
    {
        std::ofstream file("crow_test_dir.png/LICENSE");
        file << "text";
    }
    response res2;
    res2.set_static_file_info_unsafe("crow_test_dir.png/LICENSE");
    CHECK(200 == res2.code);
    CHECK("text/plain" == res2.get_header_value("Content-Type"));
    std::filesystem::remove_all("crow_test_dir.png");
} // static_file_content_type

TEST_CASE("simple_response")
{
    CHECK(100 == response(100).code);
    CHECK(200 == response("Hello there").code);
    CHECK(500 == response(500, "Internal Error?").code);

    CHECK(100 == response(100, "xml", "").code);
    CHECK("text/xml" == response(100, "xml", "").get_header_value("Content-Type"));
    CHECK(200 == response(200, "html", "").code);
    CHECK("text/html" == response(200, "html", "").get_header_value("Content-Type"));
    CHECK(500 == response(500, "html", "Internal Error?").code);
    CHECK("text/css" == response(500, "css", "Internal Error?").get_header_value("Content-Type"));
}

// Regression test for #848: moving a response dropped the compressed and manual_length_header
// flags, so a handler that returned a response by value lost them.
TEST_CASE("response_move_keeps_flags")
{
    response original("text");
#ifdef CROW_ENABLE_COMPRESSION
    original.compressed = false;
#endif
    original.manual_length_header = true;

    response constructed(std::move(original));
#ifdef CROW_ENABLE_COMPRESSION
    CHECK_FALSE(constructed.compressed);
#endif
    CHECK(constructed.manual_length_header);

    response assigned;
    assigned.skip_body = true;
    assigned = std::move(constructed);
#ifdef CROW_ENABLE_COMPRESSION
    CHECK_FALSE(assigned.compressed);
#endif
    CHECK(assigned.manual_length_header);
    // skip_body marks a HEAD request and stays with the response it was set on.
    CHECK(assigned.skip_body);
} // response_move_keeps_flags

TEST_CASE("response_clear_resets_completed")
{
    response res("text");
    CHECK_FALSE(res.is_completed());
    res.end();
    CHECK(res.is_completed());
    res.clear();
    CHECK_FALSE(res.is_completed());
} // response_clear_resets_completed
