#!/usr/bin/env bash
# Task 1.1/1.2/1.3 root-build smoke: verify the dual-library artifacts, the
# exact 16 public libweft.so exports, the explicit internal engine export
# allowlist, deterministic $ORIGIN engine loading via weft_load(NULL), and
# isolation from host LD_LIBRARY_PATH.
#
# Usage: tests/spikes/run_root_build_smoke.sh [build-dir]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${1:-${WEFT_BUILD_DIR:-$ROOT/build}}"
CC_BIN="${CC:-cc}"

LIBWEFT="$BUILD_DIR/libweft.so"
ENGINE="$BUILD_DIR/libweft-engine.so"

ENGINE_REQUIRED_EXPORTS="weft_engine_init weft_engine_cleanup \
weft_engine_dlopen weft_engine_dlsym weft_engine_dlclose \
weft_engine_dlinfo weft_engine_dlerror weft_engine_call \
weft_engine_make_callback_bridge weft_engine_set_symbol_resolver \
weft_engine_handle_signal weft_engine_set_callback_dispatcher \
weft_engine_invalidate_callback_bridge weft_engine_exec_main"
ENGINE_ALLOWED_EXPORTS="$ENGINE_REQUIRED_EXPORTS"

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

for sym in "${WEFT_SYMS[@]}"; do
    case "$sym" in
        weft_*) ;;
        *) fail "unexpected libweft.so export: $sym" ;;
    esac
done
for sym in "${ENGINE_SYMS[@]}"; do
    case " $ENGINE_ALLOWED_EXPORTS " in
        *" $sym "*) ;;
        *) fail "unauthorized libweft-engine.so export: $sym" ;;
    esac
done
for sym in $ENGINE_REQUIRED_EXPORTS; do
    printf '%s\n' "${ENGINE_SYMS[@]}" | grep -qx "$sym" || \
        fail "libweft-engine.so missing expected export $sym"
done
echo "[PASS] exports: libweft.so=${#WEFT_SYMS[@]} libweft-engine.so=${#ENGINE_SYMS[@]} (explicit allowlist)"

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-root-build-smoke.XXXXXX")"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

"$CC_BIN" -std=c11 -O2 -Wall -Wextra -I"$ROOT/include" \
    -o "$TMP_DIR/root_build_smoke" "$ROOT/tests/spikes/root_build_smoke.c" \
    -ldl || fail "failed to compile root_build_smoke"

# Exercise $ORIGIN lookup without LD_LIBRARY_PATH/LD_PRELOAD help.
env -u LD_LIBRARY_PATH -u LD_PRELOAD "$TMP_DIR/root_build_smoke" "$LIBWEFT" || \
    fail "root_build_smoke failed"

# Host LD_LIBRARY_PATH pollution: a bogus sibling-named library in an earlier
# search directory must not influence or hijack the $ORIGIN engine selection.
POISON_DIR="$TMP_DIR/poison"
mkdir -p "$POISON_DIR"
printf 'int weft_poison_engine_marker(void) { return 1; }\n' > "$TMP_DIR/poison.c"
"$CC_BIN" -shared -fPIC -o "$POISON_DIR/libweft-engine.so" "$TMP_DIR/poison.c" || \
    fail "failed to build poisonous engine fixture"
env -u LD_PRELOAD LD_LIBRARY_PATH="$POISON_DIR" \
    "$TMP_DIR/root_build_smoke" "$LIBWEFT" || \
    fail "LD_LIBRARY_PATH changed $ORIGIN engine loading"

# Without a sibling engine, a complete engine present on LD_LIBRARY_PATH must
# still not be loaded through generic dlopen() search.
NO_ORIGIN_DIR="$TMP_DIR/no-origin"
mkdir -p "$NO_ORIGIN_DIR"
cp "$LIBWEFT" "$NO_ORIGIN_DIR/libweft.so" || fail "failed to copy libweft.so"
env -u LD_PRELOAD LD_LIBRARY_PATH="$BUILD_DIR" \
    "$TMP_DIR/root_build_smoke" --expect-fail \
    "$NO_ORIGIN_DIR/libweft.so" || \
    fail "libweft loaded an engine from LD_LIBRARY_PATH instead of failing"

echo "run_root_build_smoke: PASS"
