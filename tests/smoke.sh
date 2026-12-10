#!/bin/sh
set -eu

SERVER_LOG="$(mktemp)"
./build/hello >"$SERVER_LOG" 2>&1 &
SERVER_PID=$!

cleanup() {
    kill "$SERVER_PID" 2>/dev/null || true
    wait "$SERVER_PID" 2>/dev/null || true
    rm -f "$SERVER_LOG"
}
trap cleanup EXIT INT TERM

ready=0
i=0
while [ "$i" -lt 40 ]; do
    if curl --silent --fail http://127.0.0.1:8080/health >/dev/null 2>&1; then
        ready=1
        break
    fi
    i=$((i + 1))
    sleep 0.1
done

if [ "$ready" -ne 1 ]; then
    cat "$SERVER_LOG"
    echo "server did not become ready" >&2
    exit 1
fi

home="$(curl --silent --show-error --fail http://127.0.0.1:8080/)"
health="$(curl --silent --show-error --fail http://127.0.0.1:8080/health)"
missing_status="$(curl --silent --output /dev/null --write-out '%{http_code}' http://127.0.0.1:8080/missing)"

printf '%s' "$home" | grep -q 'Hello from Mz-http'
[ "$health" = "ok" ]
[ "$missing_status" = "404" ]

echo "HTTP smoke tests passed"
