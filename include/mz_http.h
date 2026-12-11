#ifndef MZ_HTTP_H
#define MZ_HTTP_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MZ_HTTP_MAX_HEADERS 64

typedef struct {
    const char *name;
    const char *value;
} mz_http_header;

typedef struct {
    const char *method;
    const char *path;
    const char *query;
    const char *body;
    size_t body_len;
    const mz_http_header *headers;
    size_t header_count;
    const char *client_ip;   /* dotted-quad of the peer (v1.1+) */
} mz_http_request;

typedef struct {
    int status;
    const char *content_type;
    const char *body;
    size_t body_len;
} mz_http_response;

typedef struct mz_http_server mz_http_server;
typedef void (*mz_http_handler)(const mz_http_request *, mz_http_response *);

mz_http_server *mz_http_server_new(const char *host, unsigned short port);
int mz_http_route(mz_http_server *server, const char *method,
                  const char *path, mz_http_handler handler);
/* Dynamic-handler fallback (v1.1+): invoked for requests that match NO
 * registered route. Pass NULL to clear. Runs on the server thread
 * (single-threaded core), after the exact-path route table. */
int mz_http_set_dynamic_handler(mz_http_server *server,
                                mz_http_handler handler);
int mz_http_server_run(mz_http_server *server);
void mz_http_server_stop(mz_http_server *server);
void mz_http_server_free(mz_http_server *server);

/* accessors for module adapters */
unsigned short mz_http_port(const mz_http_server *server);
size_t mz_http_route_count(const mz_http_server *server);

void mz_http_response_set(mz_http_response *response, int status,
                          const char *content_type, const char *body,
                          size_t body_len);
void mz_http_response_text(mz_http_response *response, int status,
                           const char *body);
const char *mz_http_request_header(const mz_http_request *request,
                                  const char *name);

#ifdef __cplusplus
}
#endif
#endif
