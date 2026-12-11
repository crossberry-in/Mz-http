#!/usr/bin/env bash
# ============================================================
# Mz-http MZX module — end-to-end tests
#
# Requires the mozhi interpreter binary (MOZHI_BIN or built from
# $MOZHI_REPO/interpreter). Tests run against the real compiled
# module: packaging, binary-only install, import, and live HTTP
# requests. Never mocks the module.
#
# Usage: bash tests/module_test.sh [path-to-mozhi-binary]
# ============================================================
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MOZHI_BIN="${1:-${MOZHI_BIN:-}}"
if [ -z "$MOZHI_BIN" ] && [ -n "${MOZHI_REPO:-}" ] && [ -x "$MOZHI_REPO/interpreter/build/mozhi" ]; then
    MOZHI_BIN="$MOZHI_REPO/interpreter/build/mozhi"
fi
if [ -z "$MOZHI_BIN" ] || [ ! -x "$MOZHI_BIN" ]; then
    echo "module_test: mozhi binary not found (build it or set MOZHI_BIN=/path/to/mozhi)"
    exit 1
fi
MZ="$(cd "$(dirname "$MOZHI_BIN")" && pwd)/$(basename "$MOZHI_BIN")"

# ABI include dir: the vendored sdk/include ships mzx_abi.h, so the
# suite is self-contained; a mozhi-runtime/ checkout or MOZHI_BIN tree
# can override when present.
if [ -f "$ROOT/sdk/include/mzx_abi.h" ]; then
    INTERP_INC="$ROOT/sdk/include"
else
    INTERP_INC="$(pwd)/mozhi-runtime/interpreter/include"
    [ -d "$INTERP_INC" ] || INTERP_INC="${MOZHI_REPO:-$ROOT/mozhi-runtime}/interpreter/include"
    [ -d "$INTERP_INC" ] || INTERP_INC="$(cd "$(dirname "$MOZHI_BIN")/.." && pwd)/include"
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
export MOZHI_HOME="$WORK/mozhi-home"
export MOZHI_MODULE_CACHE="$WORK/module-cache"
export MOZHI_PACKAGES="$WORK/pkgs"
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0}
mkdir -p "$MOZHI_PACKAGES"

PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); }
fail() { FAIL=$((FAIL+1)); echo "FAIL: $*"; }

PORT="${MZ_HTTP_TEST_PORT:-18099}"

# per-platform artifact name (3.15.1+): pkg build names the container via
# [release.platforms] for the building machine's triple, so the test must
# look for the same name on both CI legs (x86_64 and arm64 runners).
TRIPLE="$(uname -s | tr '[:upper:]' '[:lower:]')-$(uname -m | sed 's/^amd64$/x86_64/')"
ART="mz-http-$TRIPLE.mzx"

# 1. compile the module shared library (real C toolchain output)
mkdir -p "$ROOT/build"
if ! cc -shared -fPIC -O2 -Iinclude -I"$INTERP_INC" \
        module/mz_http_module.c src/mz_http.c module/mzx_value_helpers.c \
        -o "$ROOT/build/mz-http.so" 2>"$WORK/ccerr"; then
    echo "module_test: cannot compile the module: $(head -1 "$WORK/ccerr")"
    exit 1
fi
ok

# 2. package the MZX library container
"$MZ" pkg build --format mzx "$ROOT" > "$WORK/build.out" 2>&1 || fail "pkg build --format mzx"
[ -f "$ROOT/build/$ART" ] && ok || fail "container missing ($ART)"
"$MZ" pkg verify "$ROOT/build/$ART" > "$WORK/verify.out" 2>&1 || fail "pkg verify"
grep -q "mz-http 1.1.0" "$WORK/verify.out" && ok || fail "verify identity"
grep -q "ABI v2" "$WORK/verify.out" && ok || fail "verify ABI 2 stamp"

# 3. binary-only install + source exclusion
"$MZ" i "$ROOT" --root "$MOZHI_PACKAGES" > "$WORK/install.out" 2>&1 || fail "binary-only install"
INST="$MOZHI_PACKAGES/mz-http"
for f in mozhi.toml "$ART" metadata.json; do
    [ -f "$INST/$f" ] && ok || fail "installed layout missing $f"
done
LEAKS="$(find "$INST" \( -name '*.c' -o -name '*.h' -o -name '*.so' -o -name '*.mz' -o -name '*.rs' -o -name '*.go' \) 2>/dev/null | wc -l)"
[ "$LEAKS" = "0" ] && ok || fail "source files leaked into the binary-only install"

# 4. real import + live HTTP requests
APP="$WORK/app"
mkdir -p "$APP"
cat > "$APP/app.mz" <<EOF
import mz_http

let app = mz_http.create_server($PORT)

mz_http.get(app, "/", "Hello from Mozhi")
mz_http.get(app, "/health", "OK")
mz_http.post(app, "/echo", "posted")

echo(mz_http.route_count(app))
echo(mz_http.version())
mz_http.listen(app)
EOF
# stdbuf -oL: echo() output must reach server.log even while listen()
# still blocks (stdout to a file is block-buffered otherwise, and the
# banner would only flush at process exit)
(
    cd "$APP" || exit 1
    stdbuf -oL "$MZ" app.mz > server.log 2>&1 &
    echo $! > "$APP/pid"
)
sleep 1.5

CODE_HEALTH="$(curl -s -o "$WORK/health.out" -w "%{http_code}" "http://127.0.0.1:$PORT/health" || echo 000)"
CODE_ROOT="$(curl -s -o "$WORK/root.out" -w "%{http_code}" "http://127.0.0.1:$PORT/" || echo 000)"
CODE_POST="$(curl -s -o "$WORK/post.out" -w "%{http_code}" -X POST -d 'x' "http://127.0.0.1:$PORT/echo" || echo 000)"
CODE_404="$(curl -s -o /dev/null -w "%{http_code}" "http://127.0.0.1:$PORT/missing" || echo 000)"
CODE_BADM="$(curl -s -o /dev/null -w "%{http_code}" -X DELETE "http://127.0.0.1:$PORT/health" || echo 000)"

[ "$CODE_HEALTH" = "200" ] && [ "$(cat "$WORK/health.out")" = "OK" ] && ok || fail "GET /health ($CODE_HEALTH: $(cat "$WORK/health.out" 2>/dev/null))"
[ "$CODE_ROOT" = "200" ] && [ "$(cat "$WORK/root.out")" = "Hello from Mozhi" ] && ok || fail "GET / ($CODE_ROOT)"
[ "$CODE_POST" = "200" ] && [ "$(cat "$WORK/post.out")" = "posted" ] && ok || fail "POST /echo ($CODE_POST)"
[ "$CODE_404" = "404" ] && ok || fail "404 for unknown path ($CODE_404)"
[ "$CODE_BADM" = "404" ] && ok || fail "404 for wrong-method request ($CODE_BADM)"

# server banner output from the module exports (route_count=3, version):
# asserted AFTER the graceful shutdown because the runtime flushes its
# stdout on exit (SIGTERM stops listen()); stdbuf -oL covers binaries
# without a graceful handler
kill "$(cat "$APP/pid")" 2>/dev/null
sleep 0.5
if grep -q "^3$" "$APP/server.log" && grep -q "mz-http 1.1.0 (MZX library module, ABI 2)" "$APP/server.log"; then
    ok
else
    fail "module exports inside the server program (route_count/version)"
    echo "---- server.log ----"; cat "$APP/server.log" | head -8
fi

# 5. error paths: bad port and invalid handle
cat > "$APP/bad.mz" <<'EOF'
import mz_http
echo(mz_http.create_server(99999))
EOF
(cd "$APP" && "$MZ" bad.mz 2>&1) | grep -q "port must be 1..65535" && ok || fail "port validation"
cat > "$APP/badhandle.mz" <<'EOF'
import mz_http
echo(mz_http.get(42, "/x", "y"))
EOF
(cd "$APP" && "$MZ" badhandle.mz 2>&1) | grep -q "invalid server handle" && ok || fail "invalid handle rejected"

# 6. arity enforcement via the ABI
cat > "$APP/badarity.mz" <<'EOF'
import mz_http
echo(mz_http.get(0))
EOF
(cd "$APP" && "$MZ" badarity.mz 2>&1) | grep -q "expected at least 3 argument(s)" && ok || fail "arity enforcement"

# ----------------------------------------------------------------
# 7. ABI v2: dynamic per-request Mozhi callback (request map, query,
#    client_ip, method) — live server
# ----------------------------------------------------------------
PORT2=$((PORT + 1))
cat > "$APP/dyn.mz" <<EOF
import mz_http
let app = mz_http.create_server($PORT2)
mz_http.get(app, "/health", "OK")
mz_http.on_request(app, fn(req) {
    if req.path == "/hi" {
        return {status: 200, content_type: "text/plain",
                body: "hi " + req.query + " ip=" + req.client_ip}
    }
    if req.path == "/meta" {
        return {status: 200, content_type: "application/json",
                body: "{\\"method\\": \\"" + req.method + "\\", \\"route_count\\": " + string(mz_http.route_count(app)) + "}"}
    }
    return {status: 404, content_type: "text/plain", body: "nope"}
})
echo("ready")
mz_http.listen(app)
EOF
(
    cd "$APP" || exit 1
    stdbuf -oL "$MZ" dyn.mz > dyn.log 2>&1 &
    echo $! > "$APP/pid2"
)
sleep 1.5
DYN_HI="$(curl -s --max-time 8 "http://127.0.0.1:$PORT2/hi?q=world" || echo CURLFAIL)"
[ "$DYN_HI" = "hi q=world ip=127.0.0.1" ] && ok || fail "dynamic handler request map (got: $DYN_HI)"
DYN_META="$(curl -s --max-time 8 -X POST "http://127.0.0.1:$PORT2/meta" || echo CURLFAIL)"
echo "$DYN_META" | grep -q '"method": "POST"' && ok || fail "dynamic handler sees the method (got: $DYN_META)"
CODE_D404="$(curl -s -o "$WORK/d404.out" -w "%{http_code}" --max-time 8 "http://127.0.0.1:$PORT2/none" || echo 000)"
[ "$CODE_D404" = "404" ] && [ "$(cat "$WORK/d404.out")" = "nope" ] && ok || fail "dynamic 404 path ($CODE_D404)"
CODE_HEALTH2="$(curl -s --max-time 8 "http://127.0.0.1:$PORT2/health" || echo 000)"
[ "$CODE_HEALTH2" = "OK" ] && ok || fail "static route still works beside dynamic handler"
grep -q "^ready$" "$APP/dyn.log" && ok || fail "v2 server started"
kill "$(cat "$APP/pid2")" 2>/dev/null
sleep 0.3

# 8. ABI v2: handler failure -> 500, server survives
PORT3=$((PORT + 2))
cat > "$APP/dynfail.mz" <<EOF
import mz_http
let app = mz_http.create_server($PORT3)
mz_http.on_request(app, fn(req) {
    if req.path == "/fail" {
        let z = 1 / 0
        return {status: 200, body: "never"}
    }
    return {status: 200, content_type: "text/plain", body: "fine"}
})
mz_http.listen(app)
EOF
(
    cd "$APP" || exit 1
    stdbuf -oL "$MZ" dynfail.mz > dynfail.log 2>&1 &
    echo $! > "$APP/pid3"
)
sleep 1.5
CODE_FAIL="$(curl -s -o /dev/null -w "%{http_code}" --max-time 8 "http://127.0.0.1:$PORT3/fail" || echo 000)"
[ "$CODE_FAIL" = "500" ] && ok || fail "callback failure maps to 500 ($CODE_FAIL)"
CODE_OK="$(curl -s --max-time 8 "http://127.0.0.1:$PORT3/any" || echo 000)"
[ "$CODE_OK" = "fine" ] && ok || fail "server survives a failed callback"
grep -q "handler error" "$APP/dynfail.log" && ok || fail "failure logged to stderr"
kill "$(cat "$APP/pid3")" 2>/dev/null

# 9. ABI v2: handler replacement releases the old callback; clear (0)
# restores the core default 404
PORT4=$((PORT + 3))
cat > "$APP/dynreplace.mz" <<EOF
import mz_http
let app = mz_http.create_server($PORT4)
mz_http.on_request(app, fn(req) { return "v1" })
mz_http.on_request(app, fn(req) { return "v2:" + req.method })
mz_http.on_request(app, fn(req) { return "v3" })
mz_http.on_request(app, 0)
echo("cleared")
mz_http.listen(app)
EOF
(
    cd "$APP" || exit 1
    stdbuf -oL "$MZ" dynreplace.mz > dynreplace.log 2>&1 &
    echo $! > "$APP/pid4"
)
sleep 1.5
CODE_CLR="$(curl -s -o /dev/null -w "%{http_code}" --max-time 8 "http://127.0.0.1:$PORT4/x" || echo 000)"
[ "$CODE_CLR" = "404" ] && ok || fail "cleared handler falls back to core 404 ($CODE_CLR)"
grep -q "^cleared$" "$APP/dynreplace.log" && ok || fail "replacement cycles ran"
kill "$(cat "$APP/pid4")" 2>/dev/null

# 10. ABI v2: functions nested in arrays/maps are rejected cleanly
cat > "$APP/dynnested.mz" <<'EOF'
import mz_http
let app = mz_http.create_server(19998)
let wrapped = [fn(req) { return "x" }]
mz_http.on_request(app, wrapped)
EOF
(cd "$APP" && "$MZ" dynnested.mz 2>&1) | grep -q "callback functions must be passed as direct export arguments" && ok || fail "nested function rejected"

# 11. ABI v2: repeated requests (50x) on one server
PORT5=$((PORT + 4))
cat > "$APP/dynrepeat.mz" <<EOF
import mz_http
let app = mz_http.create_server($PORT5)
mz_http.on_request(app, fn(req) {
    return {status: 200, content_type: "text/plain", body: "n:" + req.path}
})
mz_http.listen(app)
EOF
(
    cd "$APP" || exit 1
    stdbuf -oL "$MZ" dynrepeat.mz > dynrepeat.log 2>&1 &
    echo $! > "$APP/pid5"
)
sleep 1.5
REPEAT_OK=0
for i in $(seq 1 50); do
    [ "$(curl -s --max-time 8 "http://127.0.0.1:$PORT5/r" || echo X)" = "n:/r" ] && REPEAT_OK=$((REPEAT_OK+1))
done
[ $REPEAT_OK -eq 50 ] && ok || fail "repeated requests ($REPEAT_OK/50)"
kill "$(cat "$APP/pid5")" 2>/dev/null

# 12. ABI v2: simultaneous requests (15 dynamic + 15 static in parallel)
PORT6=$((PORT + 5))
cat > "$APP/dynconc.mz" <<EOF
import mz_http
let app = mz_http.create_server($PORT6)
mz_http.get(app, "/static", "STATIC-OK")
mz_http.on_request(app, fn(req) {
    return {status: 200, content_type: "text/plain", body: "dyn:" + req.path}
})
mz_http.listen(app)
EOF
(
    cd "$APP" || exit 1
    stdbuf -oL "$MZ" dynconc.mz > dynconc.log 2>&1 &
    echo $! > "$APP/pid6"
)
sleep 1.5
CPIDS=""
for i in $(seq 1 15); do
    curl -s --max-time 15 "http://127.0.0.1:$PORT6/d$i" > "$WORK/cdyn$i.out" & CPIDS="$CPIDS $!"
done
for i in $(seq 1 15); do
    curl -s --max-time 15 "http://127.0.0.1:$PORT6/static" > "$WORK/cst$i.out" & CPIDS="$CPIDS $!"
done
wait $CPIDS
DYN_OK=0; STA_OK=0
for i in $(seq 1 15); do
    [ "$(cat "$WORK/cdyn$i.out" 2>/dev/null)" = "dyn:/d$i" ] && DYN_OK=$((DYN_OK+1))
    [ "$(cat "$WORK/cst$i.out" 2>/dev/null)" = "STATIC-OK" ] && STA_OK=$((STA_OK+1))
done
[ $DYN_OK -eq 15 ] && ok || fail "concurrent dynamic requests ($DYN_OK/15)"
[ $STA_OK -eq 15 ] && ok || fail "concurrent static requests ($STA_OK/15)"
kill "$(cat "$APP/pid6")" 2>/dev/null

echo "module_test: $PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]
