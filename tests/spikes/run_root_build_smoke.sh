#!/usr/bin/env bash
# Task 1.1 root-build smoke: verify the dual-library artifacts, their agreed
# dynamic exports (16 libweft.so / 13 libweft-engine.so), and that a host
# linked only against libweft.so can load the sibling engine via weft_load(NULL).
#
# Usage: tests/spikes/run_root_build_smoke.sh [build-dir]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${1:-${WEFT_BUILD_DIR:-$ROOT/build}}"
CC_BIN="${CC:-cc}"

LIBWEFT="$BUILD_DIR/libweft.so"
ENGINE="$BUILD_DIR/libweft-engine.so"

fail() {
    echo "[FAIL] $*" >&2
    exit 1
}

[ -f "$LIBWEFT" ] || fail "missing $LIBWEFT (run cmake -S . -B build && cmake --build build -j)"
[ -f "$ENGINE" ] || fail "missing $ENGINE (root build must produce libweft-engine.so)"

count_exports() {
    nm -D --defined-only "$1" | awk '$2 ~ /^[TW]$/ {print $3}' | sort
}

mapfile -t WEFT_SYMS < <(count_exports "$LIBWEFT")
mapfile -t ENGINE_SYMS < <(count_exports "$ENGINE")
[ "${#WEFT_SYMS[@]}" -eq 16 ] || \
    fail "libweft.so has ${#WEFT_SYMS[@]} exported weft_* symbols (expected 16)"
[ "${#ENGINE_SYMS[@]}" -eq 13 ] || \
    fail "libweft-engine.so has ${#ENGINE_SYMS[@]} exported weft_engine_* symbols (expected 13)"

for sym in "${WEFT_SYMS[@]}"; do
    case "$sym" in
        weft_*) ;;
        *) fail "unexpected libweft.so export: $sym" ;;
    esac
done
for sym in "${ENGINE_SYMS[@]}"; do
    case "$sym" in
        weft_engine_*) ;;
        *) fail "unexpected libweft-engine.so export: $sym" ;;
    esac
done
printf '%s\n' "${ENGINE_SYMS[@]}" | grep -qx 'weft_engine_call' || \
    fail "libweft-engine.so missing weft_engine_call"
echo "[PASS] exports: libweft.so=${#WEFT_SYMS[@]} libweft-engine.so=${#ENGINE_SYMS[@]}"

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-root-build-smoke.XXXXXX")"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

"$CC_BIN" -std=c11 -O2 -Wall -Wextra -I"$ROOT/include" \
    -o "$TMP_DIR/root_build_smoke" "$ROOT/tests/spikes/root_build_smoke.c" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -Wl,--no-as-needed -lweft -Wl,--as-needed \
    -ldl || fail "failed to compile root_build_smoke"

# Exercise $ORIGIN lookup without LD_LIBRARY_PATH/LD_PRELOAD help.
env -u LD_LIBRARY_PATH -u LD_PRELOAD "$TMP_DIR/root_build_smoke" || \
    fail "root_build_smoke failed"
echo "run_root_build_smoke: PASS"
