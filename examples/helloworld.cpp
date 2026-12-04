#include "crow.h"

int main()
{
    crow::SimpleApp app;

    // Default: UINT64_MAX (unlimited). A finite cap rejects oversized bodies with 413.
    app.max_body_size(64ull * 1024 * 1024);

    CROW_ROUTE(app, "/")
    ([]() {
        return "Hello, world!";
    });

    app.port(18080).run();
}
