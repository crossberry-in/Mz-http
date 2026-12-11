#define _POSIX_C_SOURCE 200809L
/*
 * mz_http_module.c — MZX library module adapter over the Mz-http C core.
 *
 * Exposes the Mz-http HTTP/1.1 server core to Mozhi programs through
 * the MZX Library Module ABI v1 (mzx_abi.h):
 *
 *   import mz_http
 *   let app = mz_http.create_server(8080)
 *   mz_http.get(app, "/", "Hello from Mozhi")
 *   mz_http.get(app, "/health", "OK")
 *   mz_http.listen(app)
 *
 * Servers are returned as integer handles; routes are static responses
 * registered before listen(). listen() runs the single-threaded core
 * event loop and blocks until the process is stopped — the Mozhi
 * program's last statement is the usual shape. Module code runs inside
 * the mozhi process with full machine privileges (see docs/security.md).
 */
#include "mzx_abi.h"
#include "mz_http.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MZM_MAX_SERVERS 64

typedef struct {
    int used;
    mz_http_server* srv;
    int running;
} server_slot;

static server_slot g_servers[MZM_MAX_SERVERS];

/* static-response registry: (method, path) -> response text */
typedef struct {
    char method[16];
    char path[2048];
    char* body;
    char* content_type;
    int status;
} static_route;

static static_route* g_routes;
static size_t g_route_count;
static size_t g_route_cap;

static void registry_add(const char* method, const char* path,
                         const char* body, const char* content_type,
                         int status) {
    if (g_route_count == g_route_cap) {
        size_t ncap = g_route_cap ? g_route_cap * 2 : 16;
        static_route* grown = realloc(g_routes, ncap * sizeof(static_route));
        if (!grown) return;
        g_routes = grown;
        g_route_cap = ncap;
    }
    static_route* r = &g_routes[g_route_count++];
    snprintf(r->method, sizeof(r->method), "%s", method);
    snprintf(r->path, sizeof(r->path), "%s", path);
    r->body = strdup(body ? body : "");
    r->content_type = strdup(content_type && content_type[0]
                                 ? content_type : "text/plain; charset=utf-8");
    r->status = status;
}

static void static_route_handler(const mz_http_request* req,
                                 mz_http_response* res) {
    for (size_t i = 0; i < g_route_count; i++) {
        static_route* r = &g_routes[i];
        if (strcmp(r->method, req->method) == 0 &&
            strcmp(r->path, req->path) == 0) {
            mz_http_response_set(res, r->status, r->content_type,
                                 r->body, strlen(r->body));
            return;
        }
    }
    mz_http_response_text(res, 404, "not found");
}

/* ---------- small ABI helpers ---------- */

static mz_value* errf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return mz_value_error_new(buf);
}

static mz_value* boolv(int b) { return mz_value_bool_new(b); }

/* fetch argument i as a string (borrowed) */
static const char* arg_str(const mz_value* args, size_t i) {
    if (!args || args->type != MZ_VALUE_ARRAY || i >= args->as.a.count) return NULL;
    const mz_value* v = args->as.a.items[i];
    return v && v->type == MZ_VALUE_STRING ? v->as.s.ptr : NULL;
}

static long long arg_int(const mz_value* args, size_t i) {
    if (!args || args->type != MZ_VALUE_ARRAY || i >= args->as.a.count) return -1;
    const mz_value* v = args->as.a.items[i];
    return v && v->type == MZ_VALUE_INT ? v->as.i : -1;
}

static server_slot* slot_of(const mz_value* args, size_t i) {
    long long h = arg_int(args, i);
    if (h < 0 || h >= MZM_MAX_SERVERS || !g_servers[h].used) return NULL;
    return &g_servers[h];
}

/* ---------- exports ---------- */

static mz_value* ex_version(const mz_value* args, size_t argc) {
    (void)args; (void)argc;
    return mz_value_string_new("mz-http 1.0.2 (MZX library module, ABI 1)");
}

static mz_value* ex_create_server(const mz_value* args, size_t argc) {
    if (argc < 1 || !args || args->type != MZ_VALUE_ARRAY) {
        return errf("mz_http.create_server: expected a port argument");
    }
    long long port = arg_int(args, 0);
    if (port < 1 || port > 65535) {
        return errf("mz_http.create_server: port must be 1..65535, got %lld",
                    port);
    }
    int handle = -1;
    for (int i = 0; i < MZM_MAX_SERVERS; i++) {
        if (!g_servers[i].used) { handle = i; break; }
    }
    if (handle < 0) {
        return errf("mz_http.create_server: server handle limit (%d) reached",
                    MZM_MAX_SERVERS);
    }
    mz_http_server* srv = mz_http_server_new("127.0.0.1", (unsigned short)port);
    if (!srv) {
        return errf("mz_http.create_server: cannot create the server");
    }
    g_servers[handle].used = 1;
    g_servers[handle].srv = srv;
    g_servers[handle].running = 0;
    return mz_value_int_new(handle);
}

static mz_value* register_route(const mz_value* args, size_t argc,
                                const char* method, const char* who) {
    if (argc < 3) return errf("mz_http.%s: expected (server, path, body)", who);
    server_slot* s = slot_of(args, 0);
    if (!s) return errf("mz_http.%s: invalid server handle", who);
    const char* path = arg_str(args, 1);
    const char* body = arg_str(args, 2);
    const char* ctype = argc > 3 ? arg_str(args, 3) : NULL;
    if (!path || !path[0] || path[0] != '/') {
        return errf("mz_http.%s: path must start with '/'", who);
    }
    if (!body) return errf("mz_http.%s: body must be a string", who);
    if (mz_http_route(s->srv, method, path, static_route_handler) != 0) {
        return errf("mz_http.%s: cannot register route %s %s "
                    "(uppercase method, exact-path routes, 256 route limit)",
                    who, method, path);
    }
    registry_add(method, path, body, ctype, 200);
    return boolv(1);
}

static mz_value* ex_get(const mz_value* args, size_t argc) {
    return register_route(args, argc, "GET", "get");
}

static mz_value* ex_post(const mz_value* args, size_t argc) {
    return register_route(args, argc, "POST", "post");
}

static mz_value* ex_listen(const mz_value* args, size_t argc) {
    if (argc < 1) return errf("mz_http.listen: expected a server handle");
    server_slot* s = slot_of(args, 0);
    if (!s) return errf("mz_http.listen: invalid server handle");
    if (s->running) return errf("mz_http.listen: server is already running");
    s->running = 1;
    int rc = mz_http_server_run(s->srv);
    s->running = 0;
    if (rc != 0) {
        return errf("mz_http.listen: server loop failed (bind or runtime "
                    "error on port %u)", (unsigned)mz_http_port(s->srv));
    }
    return boolv(1);
}

static mz_value* ex_stop(const mz_value* args, size_t argc) {
    if (argc < 1) return errf("mz_http.stop: expected a server handle");
    server_slot* s = slot_of(args, 0);
    if (!s) return errf("mz_http.stop: invalid server handle");
    mz_http_server_stop(s->srv);
    return boolv(1);
}

static mz_value* ex_drop(const mz_value* args, size_t argc) {
    if (argc < 1) return errf("mz_http.drop: expected a server handle");
    (void)arg_int(args, 0);
    server_slot* s = slot_of(args, 0);
    if (!s) return errf("mz_http.drop: invalid server handle");
    mz_http_server_free(s->srv);
    s->srv = NULL;
    s->used = 0;
    return boolv(1);
}

static mz_value* ex_route_count(const mz_value* args, size_t argc) {
    if (argc < 1) return errf("mz_http.route_count: expected a server handle");
    server_slot* s = slot_of(args, 0);
    if (!s) return errf("mz_http.route_count: invalid server handle");
    return mz_value_int_new((long long)mz_http_route_count(s->srv));
}

static mz_value* ex_port(const mz_value* args, size_t argc) {
    if (argc < 1) return errf("mz_http.port: expected a server handle");
    server_slot* s = slot_of(args, 0);
    if (!s) return errf("mz_http.port: invalid server handle");
    return mz_value_int_new((long long)mz_http_port(s->srv));
}

/* ---------- module descriptor ---------- */

static const mz_export k_exports[] = {
    { "version",       0, ex_version },
    { "create_server", 1, ex_create_server },
    { "get",           3, ex_get },
    { "post",          3, ex_post },
    { "listen",        1, ex_listen },
    { "stop",          1, ex_stop },
    { "drop",          1, ex_drop },
    { "route_count",   1, ex_route_count },
    { "port",          1, ex_port },
};

const mz_module_desc* mz_module_init(void) {
    static const mz_module_desc desc = {
        "mz-http",           /* matches the manifest package name */
        "1.0.2",
        MZX_ABI_VERSION,
        sizeof(k_exports) / sizeof(k_exports[0]),
        k_exports,
    };
    return &desc;
}

void mz_module_shutdown(void) {
    for (int i = 0; i < MZM_MAX_SERVERS; i++) {
        if (g_servers[i].used && g_servers[i].srv) {
            mz_http_server_stop(g_servers[i].srv);
            mz_http_server_free(g_servers[i].srv);
            g_servers[i].srv = NULL;
            g_servers[i].used = 0;
        }
    }
    for (size_t i = 0; i < g_route_count; i++) {
        free(g_routes[i].body);
        free(g_routes[i].content_type);
    }
    free(g_routes);
    g_routes = NULL;
    g_route_count = g_route_cap = 0;
}
