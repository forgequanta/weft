#!/usr/bin/env bash
# Task 5.6 spike: build and run the public loader API smoke test.
#
# Uses the prebuilt build/libweft.so and build/libweft-engine.so.  NEVER runs
# cmake or rebuilds third_party/box64/build/box64.  Guest .so fixtures and the
# host test binary are produced under a private temporary directory.
#
# Environment:
#   WEFT_BUILD_DIR  build directory containing libweft.so/libweft-engine.so
#                   (default: <repo>/build)
#   CC              host C compiler (default: cc)
#   ZIG             zig executable for the x86_64 guest fixture (default: zig)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$ROOT/build}"
CC_BIN="${CC:-cc}"
ZIG_BIN="${ZIG:-zig}"

LIBWEFT="$BUILD_DIR/libweft.so"
ENGINE="$BUILD_DIR/libweft-engine.so"

if [ ! -s "$LIBWEFT" ]; then
    echo "[FAIL] public_loader_smoke: missing $LIBWEFT (run cmake --build $BUILD_DIR --target weft)" >&2
    exit 1
fi
if [ ! -s "$ENGINE" ]; then
    echo "[BLOCKED] public_loader_smoke: missing $ENGINE; task 2.2/2.3 engine is required (do not rebuild box64 here)" >&2
    exit 1
fi

if ! command -v "$ZIG_BIN" >/dev/null 2>&1; then
    echo "[FAIL] public_loader_smoke: zig compiler not found: $ZIG_BIN" >&2
    exit 127
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-public-loader.XXXXXX")"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_SRC="$ROOT/tests/initial/guest_basic.c"
GUEST_SO="$TMP_DIR/guest_basic.so"
if [ ! -f "$GUEST_SRC" ]; then
    echo "[FAIL] public_loader_smoke: guest source missing: $GUEST_SRC" >&2
    exit 1
fi
if ! "$ZIG_BIN" cc -target x86_64-linux-gnu -shared -fPIC -O2 \
    -o "$GUEST_SO" "$GUEST_SRC"; then
    echo "[FAIL] public_loader_smoke: failed to build guest .so" >&2
    exit 1
fi

RUNNER="$TMP_DIR/public_loader_smoke"
echo "== build host smoke =="
"$CC_BIN" -std=gnu11 -O2 -Wall -Wextra \
    -I"$ROOT/include" \
    -o "$RUNNER" "$ROOT/tests/spikes/public_loader_smoke.c" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" \
    -Wl,--no-as-needed -lweft -lweft-engine -Wl,--as-needed \
    -ldl -lpthread

echo "== run host smoke =="
export LD_LIBRARY_PATH="$BUILD_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
"$RUNNER" "$GUEST_SO"
rc=$?
if [ "$rc" -ne 0 ]; then
    echo "[FAIL] public_loader_smoke: runner failed with exit code $rc" >&2
    exit "$rc"
fi
echo "public_loader_smoke: PASS"
