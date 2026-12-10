# Architecture

## Repository boundary

All code in this project lives in `crossberry-in/Mz-http`. The Mozhi compiler,
interpreter, runtime, and documentation repositories are read-only dependencies
for research; this project does not patch them.

## Layers

1. **C transport core** — IPv4 TCP listener, bounded request parser, route
   dispatch, and response serialization.
2. **C API** — opaque server handle and request/response structures in
   `include/mz_http.h`.
3. **Mozhi adapter (future)** — a separate integration layer. It must use a
   supported external interface and must not assume source-level FFI exists.
4. **Mozhi application layer (future)** — ergonomic `.mz` routing and handler
   definitions after the adapter contract is proven.

## Why the adapter is separate

The current Mozhi interpreter has built-in `web` and `http` modules compiled
into its native module registry. Its documented external native-function
registration and source-level C FFI are not currently available as a general
public interface. The experimental native scalar CLI also rejects imports.
Therefore the first commit establishes a reusable C core and avoids shipping
an `.mz` example that cannot actually run against this repository.

## Planned adapter options

- A host-side bridge that embeds/hosts Mozhi through a supported public C API,
  if the API exposes the required callback registration and lifetime controls.
- A separate process/IPC adapter if no supported in-process registration API
  exists. IPC must use a framed protocol, bounded messages, timeouts, and
  explicit process lifecycle management.

No option will require changing the `crossberry-in/mozhi` repository.
