// Compile-only test: the amalgamated header must build in the RTTI-free
// configuration documented by crow/file_body_sink.h. The file sink is
// deliberately excluded from crow_all.h; if it (or another RTTI dependency)
// is ever pulled back in, this translation unit stops compiling with
// -fno-rtti.
#include "crow_all.h"

void crow_amalgamated_no_rtti_compile_test()
{
    crow::SimpleApp app;
    (void)app;
}