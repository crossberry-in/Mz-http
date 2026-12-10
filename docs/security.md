# Security notes

This is an early development server core, not a hardened internet-facing server.

- Bind to `127.0.0.1` for local development. Binding to `0.0.0.0` exposes the
  service on network interfaces and should be done only intentionally.
- Request headers are capped at 64 KiB; request bodies are capped at 1 MiB.
- Each connection is closed after one response.
- Chunked transfer encoding is rejected rather than partially parsed.
- The initial implementation is single-threaded and has no TLS.
- Do not place secrets in response bodies or logs.
- Run behind a maintained TLS-terminating reverse proxy for public deployments.
- Review and fuzz the parser before treating this as production-ready.
