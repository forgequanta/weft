#!/usr/bin/env bash
# ABI / variadic guest suite for Weft (task 3.6, TDD red contract).
#
# Usage:
#   run.sh [--compile] [--no-fork] [--tamper]
#
# --compile   compile guest_abi.c/guest_va.c with build_guest.sh and
#             syntax-check the host runner; do not link or execute.
# --no-fork   pass fork isolation off to the host runner (debugging).
# --tamper    corrupt one expected value; runner must FAIL.
#
# Environment:
#   WEFT_BUILD_DIR  build directory holding libweft.so (default <repo>/build)
#   WEFT_NO_FORK=1  same as --no-fork
#   CC              host C compiler (default cc)

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
CC_BIN="${CC:-cc}"

COMPILE_ONLY=0
NO_FORK=0
TAMPER=0

for arg in "$@"; do
    case "$arg" in
        --compile)
            COMPILE_ONLY=1
            ;;
        --no-fork)
            NO_FORK=1
            ;;
        --tamper)
            TAMPER=1
            ;;
        -h|--help)
            sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "[FAIL] abi: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi

if [ "${WEFT_NO_FORK:-0}" = "1" ]; then
    NO_FORK=1
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-abi.XXXXXX")"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_ABI="$TMP_DIR/guest_abi.so"
GUEST_VA="$TMP_DIR/guest_va.so"
RUNNER_OBJ="$TMP_DIR/abi_runner.o"
RUNNER_BIN="$TMP_DIR/abi_runner"

if [ ! -f "$INITIAL_DIR/guest_abi.c" ] || [ ! -f "$INITIAL_DIR/guest_va.c" ]; then
    echo "[FAIL] abi.compile: guest source files missing" >&2
    exit 1
fi

if ! "$INITIAL_DIR/build_guest.sh" "$INITIAL_DIR/guest_abi.c" "$GUEST_ABI"; then
    echo "[FAIL] abi.compile: failed to compile guest_abi.c" >&2
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" "$INITIAL_DIR/guest_va.c" "$GUEST_VA"; then
    echo "[FAIL] abi.compile: failed to compile guest_va.c" >&2
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    if ! "$CC_BIN" -std=c11 -Wall -Wextra \
        -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
        -c "$SCRIPT_DIR/abi_runner.c" -o "$RUNNER_OBJ"; then
        echo "[FAIL] abi.compile: failed to syntax-check abi_runner.c" >&2
        exit 1
    fi
    echo "[PASS] abi.compile"
    exit 0
fi

if [ ! -f "$BUILD_DIR/libweft.so" ]; then
    echo "[FAIL] abi.link: $BUILD_DIR/libweft.so not found (run cmake --build build)" >&2
    exit 1
fi
if [ ! -f "$BUILD_DIR/libweft-engine.so" ]; then
    echo "[FAIL] abi.link: $BUILD_DIR/libweft-engine.so not found (run cmake --build build)" >&2
    exit 1
fi

LINK_LOG="$TMP_DIR/host_link.log"
if ! "$CC_BIN" -std=c11 -Wall -Wextra \
    -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
    "$SCRIPT_DIR/abi_runner.c" \
    -L "$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -Wl,--no-as-needed \
    -lweft -lweft-engine \
    -ldl -lpthread -lm -o "$RUNNER_BIN" \
    2>"$LINK_LOG"; then
    echo "[FAIL] abi.link: failed to compile/link host runner against $BUILD_DIR/libweft.so" >&2
    head -n 8 "$LINK_LOG" >&2 || true
    total_lines="$(wc -l < "$LINK_LOG" 2>/dev/null || echo 0)"
    if [ "$total_lines" -gt 8 ]; then
        echo "  ... ($((total_lines - 8)) more linker lines)" >&2
    fi
    exit 1
fi

RUN_ARGS=("$GUEST_ABI" "$GUEST_VA")
if [ "$NO_FORK" -eq 1 ]; then
    RUN_ARGS+=(--no-fork)
fi
if [ "$TAMPER" -eq 1 ]; then
    RUN_ARGS+=(--tamper)
fi

"$RUNNER_BIN" "${RUN_ARGS[@]}"
rc=$?
exit "$rc"
