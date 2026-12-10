#include "mz_http.h"
#include <stdio.h>
#include <string.h>

static void home(const mz_http_request *request, mz_http_response *response) {
    (void)request;
    const char *html =
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<title>Mz-http</title></head><body>"
        "<h1>Hello from Mz-http</h1><p>C HTTP server core is running.</p>"
        "</body></html>";
    mz_http_response_set(response, 200, "text/html; charset=utf-8",
                         html, strlen(html));
}

static void health(const mz_http_request *request, mz_http_response *response) {
    (void)request;
    mz_http_response_text(response, 200, "ok\n");
}

int main(void) {
    mz_http_server *server = mz_http_server_new("127.0.0.1", 8080);
    if (!server) {
        fputs("failed to create server\n", stderr);
        return 1;
    }
    if (mz_http_route(server, "GET", "/", home) != 0 ||
        mz_http_route(server, "GET", "/health", health) != 0) {
        fputs("failed to register routes\n", stderr);
        mz_http_server_free(server);
        return 1;
    }
    puts("Mz-http listening at http://127.0.0.1:8080");
    int result = mz_http_server_run(server);
    mz_http_server_free(server);
    return result == 0 ? 0 : 1;
}
