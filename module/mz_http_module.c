#define _POSIX_C_SOURCE 200809L
/*
 * mz_http_module.c — MZX library module adapter over the Mz-http C core.
 *
 * ABI v1 surface (unchanged, static routes):
 *
 *   import mz_http
 *   let app = mz_http.create_server(8080)
 *   mz_http.get(app, "/", "Hello from Mozhi")
 *   mz_http.listen(app)
 *
 * ABI v2 surface (dynamic per-request Mozhi callbacks):
 *
 *   import mz_http
 *   let app = mz_http.create_server(8080)
 *   mz_http.on_request(app, fn(req)
 *       return {status: 200, content_type: "text/plain",
 *               body: "hello " + req.path + " from " + req.client_ip}
 *   end)
 *   mz_http.listen(app)
 *
 * The dynamic handler receives one argument — a request map with
 * method, path, query, client_ip, headers (map) and body (string, only
 * when the request had a body) — plus a context map {request_id,
 * server}. Its return value is a response map {status, content_type,
 * body} with defaults 200 / "text/plain; charset=utf-8" / "".
 *
 * Dispatch order per request: exact-path static routes first (v1
 * behavior preserved), else the dynamic handler. Requests are handled
 * one at a time (single-threaded core); every Mozhi callback runs
 * under the runtime's callback lock, so concurrent modules and the
 * interpreter stay isolated (MZX ABI v2 contract, docs/MZX_ABI_V2.md
 * in the runtime repo).
 *
 * Servers are integer handles. listen() runs the single-threaded core
 * event loop and blocks until the process is stopped. Module code runs
 * inside the mozhi process with full machine privileges (see
 * docs/security.md).
 */
#include "mzx_abi.h"
#include "mz_http.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MZM_MAX_SERVERS 64
#define MZM_MAX_HEADERS 64

/* Host API (ABI v2), stored by mz_module_init2. NULL when the runtime
 * bound the module through the v1-only path (then on_request reports a
 * clear error instead of misbehaving). */
static const mz_host_api* g_host = NULL;

typedef struct {
    int used;
    mz_http_server* srv;
    int running;
    unsigned long long handler_cb;   /* MZ_VALUE_CALLBACK handle, 0 = none */
    char* dyn_body;                  /* dynamic-response buffers, kept     */
    char* dyn_ctype;                 /* alive until write_response         */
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

/* ---------- dynamic per-request callbacks (ABI v2) ---------- */

/* Release a server's dynamic handler (explicit registry cleanup). */
static void slot_release_handler(server_slot* s) {
    if (s->handler_cb && g_host) g_host->callback_release(s->handler_cb);
    s->handler_cb = 0;
}

static void slot_free_dyn(server_slot* s) {
    free(s->dyn_body);
    free(s->dyn_ctype);
    s->dyn_body = NULL;
    s->dyn_ctype = NULL;
}

/* Slot currently running listen() on the interpreter thread (set in
 * ex_listen, cleared after the loop returns — single-threaded core, so
 * this is race-free and gives the C-core fallback a way to find both
 * the callback handle and the response-buffer owner). */
static server_slot* g_active_listener = NULL;

/* Build the request map the callback receives:
 * {method, path, query, client_ip, headers:{...}, body?} */
static mz_value* build_request_map(const mz_host_api* host,
                                   const mz_http_request* req) {
    mz_value* map = host->value_map_new(8);
    if (!map) return NULL;
    host->value_map_set(map, "method",
                        host->value_string_new(req->method ? req->method : ""));
    host->value_map_set(map, "path",
                        host->value_string_new(req->path ? req->path : "/"));
    host->value_map_set(map, "query",
                        host->value_string_new(req->query ? req->query : ""));
    host->value_map_set(map, "client_ip",
                        host->value_string_new(req->client_ip ? req->client_ip : ""));
    mz_value* headers = host->value_map_new(req->header_count);
    if (headers) {
        for (size_t i = 0; req->headers && i < req->header_count && i < MZM_MAX_HEADERS; i++) {
            if (!req->headers[i].name || !req->headers[i].value) continue;
            /* map_set copies the key; the header value becomes a
             * host-owned string value */
            host->value_map_set(headers, req->headers[i].name,
                                host->value_string_new(req->headers[i].value));
        }
    }
    host->value_map_set(map, "headers", headers);
    if (req->body && req->body_len > 0) {
        host->value_map_set(map, "body",
                            host->value_string_len_new(req->body, req->body_len));
    }
    return map;
}

/* Parse the handler's response map into the core response. */
static void apply_response_map(const mz_host_api* host, mz_value* ret,
                               mz_http_response* res) {
    (void)host;   /* response maps are parsed from the value tree */
    const char* body = NULL;
    const char* ctype = NULL;
    long long status = 200;
    if (ret && ret->type == MZ_VALUE_MAP) {
        for (size_t i = 0; i < ret->as.m.count; i++) {
            const char* k = ret->as.m.keys[i];
            const mz_value* v = ret->as.m.values[i];
            if (!k || !v) continue;
            if (strcmp(k, "status") == 0 && v->type == MZ_VALUE_INT)
                status = v->as.i;
            else if (strcmp(k, "content_type") == 0 && v->type == MZ_VALUE_STRING)
                ctype = v->as.s.ptr;
            else if (strcmp(k, "body") == 0 && v->type == MZ_VALUE_STRING)
                body = v->as.s.ptr;
        }
    } else if (ret && ret->type == MZ_VALUE_STRING) {
        body = ret->as.s.ptr;    /* a bare string return = 200 text body */
    }
    /* copy body/content-type into adapter-owned buffers: the host value
     * tree is freed by the caller, but the core writes the response
     * after the handler returns. */
    slot_free_dyn(g_active_listener);
    if (body) {
        char* nb = strdup(body);
        if (nb && g_active_listener) g_active_listener->dyn_body = nb;
        body = nb;
    }
    if (ctype && ctype[0]) {
        char* nc = strdup(ctype);
        if (nc && g_active_listener) g_active_listener->dyn_ctype = nc;
        ctype = nc;
    }
    mz_http_response_set(res,
                         (int)(status >= 100 && status <= 599 ? status : 200),
                         ctype && ctype[0] ? ctype : "text/plain; charset=utf-8",
                         body ? body : "",
                         body ? strlen(body) : 0);
}

/* C-core fallback handler: no static route matched. */
static void dynamic_route_handler(const mz_http_request* req,
                                  mz_http_response* res) {
    const mz_host_api* host = g_host;
    server_slot* s = g_active_listener;
    if (!host || !s || !s->handler_cb) {
        mz_http_response_text(res, 404, "not found");
        return;
    }
    /* request-scoped context: {request_id, server}; the host tracks the
     * scope and the ids let a module correlate its own per-request
     * state across callbacks */
    unsigned long long request_id = host->request_begin("mz-http dynamic handler");
    mz_value* map = build_request_map(host, req);
    mz_value* ctx = host->value_map_new(2);
    mz_value* args = host->value_array_new(1);
    if (!map || !args || !ctx) {
        host->value_free(map);
        host->value_free(ctx);
        host->value_free(args);
        if (request_id) host->request_end(request_id);
        mz_http_response_text(res, 500, "internal server error");
        return;
    }
    host->value_map_set(ctx, "request_id", host->value_int_new((long long)request_id));
    host->value_map_set(ctx, "server",
                        host->value_int_new((long long)(s - g_servers)));
    host->value_array_push(args, map);   /* args owns the map now */
    char errbuf[512] = {0};
    mz_value* ret = host->callback_invoke(s->handler_cb, args, ctx,
                                          errbuf, sizeof(errbuf));
    if (request_id) host->request_end(request_id);
    if (!ret) {
        fprintf(stderr, "mz-http: callback invoke failed: %s\n",
                errbuf[0] ? errbuf : "unknown error");
        mz_http_response_text(res, 500, "internal server error");
        return;
    }
    if (ret->type == MZ_VALUE_ERROR) {
        fprintf(stderr, "mz-http: handler error: %s\n",
                ret->as.e.message ? ret->as.e.message : "unknown error");
        mz_http_response_text(res, 500, "internal server error");
        host->value_free(ret);
        return;
    }
    apply_response_map(host, ret, res);
    host->value_free(ret);
}

/* ---------- exports ---------- */

static mz_value* ex_version(const mz_value* args, size_t argc) {
    (void)args; (void)argc;
    return mz_value_string_new("mz-http 1.1.0 (MZX library module, ABI 2)");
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
    g_servers[handle].handler_cb = 0;
    g_servers[handle].dyn_body = NULL;
    g_servers[handle].dyn_ctype = NULL;
    return mz_value_int_new(handle);
}

/* on_request(server, callback) — register a Mozhi function as the
 * dynamic handler; on_request(server, 0) clears it. Replaces (and
 * releases) any previous handler. Requires the ABI v2 host API. */
static mz_value* ex_on_request(const mz_value* args, size_t argc) {
    if (argc < 2 || !args || args->type != MZ_VALUE_ARRAY) {
        return errf("mz_http.on_request: expected (server, handler)");
    }
    server_slot* s = slot_of(args, 0);
    if (!s) return errf("mz_http.on_request: invalid server handle");
    if (!g_host) {
        return errf("mz_http.on_request: dynamic callbacks need a Mozhi "
                    "runtime with MZX ABI 2 support (update Mozhi)");
    }
    const mz_value* h = args->as.a.items[1];
    if (!h || h->type == MZ_VALUE_NULL ||
        (h->type == MZ_VALUE_INT && h->as.i == 0)) {
        slot_release_handler(s);
        mz_http_set_dynamic_handler(s->srv, NULL);
        return boolv(1);
    }
    if (h->type != MZ_VALUE_CALLBACK) {
        return errf("mz_http.on_request: handler must be a function "
                    "(got type %d)", (int)h->type);
    }
    unsigned long long cb = (unsigned long long)h->as.i;
    if (cb == 0) {
        return errf("mz_http.on_request: invalid callback handle");
    }
    slot_release_handler(s);   /* replace: release the previous handler */
    s->handler_cb = cb;
    mz_http_set_dynamic_handler(s->srv, dynamic_route_handler);
    return boolv(1);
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
    g_active_listener = s;
    int rc = mz_http_server_run(s->srv);
    g_active_listener = NULL;
    s->running = 0;
    slot_free_dyn(s);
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
    slot_release_handler(s);
    slot_free_dyn(s);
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
    { "on_request",    2, ex_on_request },
    { "get",           3, ex_get },
    { "post",          3, ex_post },
    { "listen",        1, ex_listen },
    { "stop",          1, ex_stop },
    { "drop",          1, ex_drop },
    { "route_count",   1, ex_route_count },
    { "port",          1, ex_port },
};

/* The descriptor reports ABI 2 (MZX_ABI_LATEST): a runtime without v2
 * support rejects the module with PKG013 ("update Mozhi") instead of
 * binding a module whose dynamic-handler export could never work. */
static const mz_module_desc k_desc = {
    "mz-http",           /* matches the manifest package name */
    "1.1.0",
    MZX_ABI_LATEST,
    sizeof(k_exports) / sizeof(k_exports[0]),
    k_exports,
};

const mz_module_desc* mz_module_init(void) {
    return &k_desc;
}

/* ABI v2: capture the host API. The descriptor is shared with the v1
 * entry (both report ABI 2); the loader binds callbacks only when it
 * actually called init2. */
const mz_module_desc* mz_module_init2(const mz_host_api* host) {
    if (host && host->version >= MZX_ABI_LATEST &&
        host->size >= sizeof(mz_host_api)) {
        g_host = host;
    }
    return &k_desc;
}

unsigned mz_module_capabilities(void) {
    return MZX_CAP_CALLBACKS;
}

void mz_module_shutdown(void) {
    for (int i = 0; i < MZM_MAX_SERVERS; i++) {
        if (g_servers[i].used && g_servers[i].srv) {
            mz_http_server_stop(g_servers[i].srv);
            mz_http_server_free(g_servers[i].srv);
            g_servers[i].srv = NULL;
            g_servers[i].used = 0;
        }
        g_servers[i].handler_cb = 0;   /* handles are swept by the host */
        slot_free_dyn(&g_servers[i]);
    }
    for (size_t i = 0; i < g_route_count; i++) {
        free(g_routes[i].body);
        free(g_routes[i].content_type);
    }
    free(g_routes);
    g_routes = NULL;
    g_route_count = g_route_cap = 0;
}
