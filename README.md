# Mz-http

**C HTTP/1.1 server core for Mozhi applications.**

This repository is intentionally self-contained. It does not modify, vendor, or patch
`crossberry-in/mozhi`.

## Current status

- [x] Small POSIX C server core with exact-method/exact-path routing.
- [x] Bounded HTTP request parsing and response writing.
- [x] Example C application and Makefile.
- [ ] Mozhi-facing adapter.
- [ ] Mozhi package metadata and install/release automation.

The current release is a **C library/server core**, not yet a direct `.mz` FFI
module. The existing Mozhi interpreter has built-in `web`/`http` modules, but
its documented external C registration/source-level FFI is not available in
the native scalar toolchain. This project will not pretend that an unsupported
`.mz` import works. A separate adapter will be designed without changing the
Mozhi compiler/runtime repository.

## Build

Requirements: a POSIX system, C11 compiler, and Make.

```sh
make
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
- Exact method + path routes.
- `Connection: close` responses.
- Single-threaded event loop; suitable as a small baseline, not a production
  reverse proxy or high-concurrency server.
- Chunked request bodies, keep-alive, TLS, multipart parsing, and async handlers
  are not implemented yet.

See [architecture](docs/architecture.md) and [security notes](docs/security.md).
