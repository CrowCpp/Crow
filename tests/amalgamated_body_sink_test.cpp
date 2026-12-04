// Compile-only test: the generated single header must expose FileBodySink.
// The header is opt-in for modular builds but is part of crow_all.h; if it is
// dropped from CROW_AMALGAMATED_HEADERS, this translation unit stops compiling.
#include "crow_all.h"

void crow_amalgamated_body_sink_compile_test()
{
    crow::request req;
    (void)crow::FileBodySink::from(req);
    (void)crow::FileBodySink::factory();
}