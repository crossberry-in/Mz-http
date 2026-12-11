# Mz-http

**C HTTP/1.1 server core for Mozhi applications, delivered as an MZX binary module.**

This repository is intentionally self-contained. It does not modify, vendor, or patch
`crossberry-in/mozhi`.

## Current status

- [x] Small POSIX C server core with exact-method/exact-path routing
      plus a dynamic-handler fallback and peer-IP capture (v1.1+).
- [x] Bounded HTTP request parsing and response writing.
- [x] Example C application and Makefile.
- [x] Mozhi-facing adapter: an MZX library module (ABI 2) in `module/`
      — static routes (ABI v1 surface, unchanged) AND dynamic
      per-request Mozhi callbacks via `on_request` (ABI v2).
- [x] Mozhi package metadata (`mozhi.toml`) and self-contained release
      automation (`.github/workflows/release.yml`: multi-platform
      matrix, per-platform artifacts + merged release manifest).

## Dynamic per-request Mozhi handlers (ABI v2)

v1.1.0 adds `on_request`: a Mozhi function invoked for every request
that matches no static route. The handler receives a request map
(`method`, `path`, `query`, `client_ip`, `headers`, `body`) plus a
context map (`request_id`, `server`) and returns a response map
(`status`, `content_type`, `body` — a bare string return is a 200 text
body). Handler runtime errors become HTTP 500 with a generic body; the
server keeps serving. Handlers can be replaced or cleared
(`on_request(app, 0)`) at any time; replacing releases the previous
callback handle.

```rust
import mz_http

let app = mz_http.create_server(8080)
mz_http.get(app, "/health", "OK")        # static (ABI v1 surface)
mz_http.on_request(app, fn(req) {        # dynamic (ABI v2)
    return {status: 200, content_type: "text/plain",
            body: "echo: " + req.path + " (" + req.method + ")"}
})
mz_http.listen(app)
```

Callbacks run under the runtime's callback lock (serialized Mozhi
evaluation — the same model as the built-in `web` module). Requires
Mozhi with MZX ABI v2 support (Mozhi 3.16+). See `MZX_ABI_V2.md` in
the runtime repository for the full contract.

## Use from Mozhi (binary-only install)

Users install the compiled module from a GitHub Release — no C toolchain
is needed on the user's machine:

```sh
mz install @crossberry-in/Mz-http
# or a pinned version:
mz install @crossberry-in/Mz-http@1.0.0
```

The install contains only the verified container and metadata:

```
~/.mozhi/packages/mz-http/
├── mozhi.toml
├── mz-http.mzx
└── metadata.json
```

Then use it in a Mozhi program:

```rust
import mz_http

let app = mz_http.create_server(8080)

mz_http.get(app, "/", "Hello from Mozhi")
mz_http.get(app, "/health", "OK")

mz_http.listen(app)
```

Module API (MZX library module, ABI 1):

| Export | Arguments | Result |
| --- | --- | --- |
| `version()` | — | module version string |
| `create_server(port)` | 1..65535 | server handle (int) |
| `get(handle, path, body[, content_type])` | — | `true` or error |
| `post(handle, path, body[, content_type])` | — | `true` or error |
| `listen(handle)` | blocks, runs the event loop | `true` or error |
| `stop(handle)` / `drop(handle)` | — | `true` or error |
| `route_count(handle)` / `port(handle)` | — | int |

Routes are exact method+path static responses registered before
`listen()`; `listen()` blocks (it is the program's last statement in
the usual shape). Unknown paths answer 404.

## Build

Requirements: a POSIX system, C11 compiler, and Make.

```sh
make            # C core + example executable
make module-so  # build/mz-http.so (needs MOZHI_REPO=…/mozhi for mzx_abi.h)
./build/hello
```

Then visit `http://127.0.0.1:8080/`.

## C API

```c
#include "mz_http.h"

static void home(const mz_http_request *req, mz_http_response *res) {
    (void)req;
    mz_http_response_text(res, 200, "Hello from Mz-http");
}

int main(void) {
    mz_http_server *server = mz_http_server_new("127.0.0.1", 8080);
    if (!server) return 1;
    if (mz_http_route(server, "GET", "/", home) != 0) return 1;
    int result = mz_http_server_run(server);
    mz_http_server_free(server);
    return result == 0 ? 0 : 1;
}
```

## Scope and limitations (initial core)

- HTTP/1.1 request line and headers; one request per connection.
- `Content-Length` request bodies up to 1 MiB.
- Exact method + path routes with static responses (no per-request
  Mozhi callbacks in the module adapter yet — the interpreter's
  built-in `web` module covers dynamic handlers).
- `Connection: close` responses.
- Single-threaded event loop; suitable as a small baseline, not a production
  reverse proxy or high-concurrency server.
- Chunked request bodies, keep-alive, TLS, multipart parsing, and async handlers
  are not implemented yet.

## Tests

```sh
# against a locally built mozhi interpreter:
MOZHI_BIN=/path/to/mozhi bash tests/module_test.sh
```

The suite compiles the module, packages the container, installs it
binary-only, imports it in a real Mozhi program and performs live HTTP
requests. See [architecture](docs/architecture.md) and [security notes](docs/security.md).
