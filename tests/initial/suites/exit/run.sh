#!/usr/bin/env bash
# Exit semantics suite (task 2.6, design D5).
#
# Usage:
#   run.sh [--compile] [--no-fork]
#
# --compile   build/check the x86_64 guest .so and host runner; exit 0 with
#             "[PASS] exit.compile" without executing cases.
# --no-fork   accepted for runner compatibility; terminating exit cases always
#             execute in a forked child process so the runner cannot be killed.
#
# Environment:
#   WEFT_BUILD_DIR   build dir with libweft.so + libweft-engine.so (default <repo>/build)
#   CC               host C compiler (default cc)
#   ZIG              zig compiler (forwarded to build_guest.sh)

set -u

LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
CC_BIN="${CC:-cc}"

COMPILE_ONLY=0
NO_FORK=0
for arg in "$@"; do
    case "$arg" in
        --compile)
            COMPILE_ONLY=1
            ;;
        --no-fork)
            NO_FORK=1
            ;;
        -h|--help)
            sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "[FAIL] exit: unknown argument: $arg" >&2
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

MKTEMP_BASE="$BUILD_DIR/mktemp"
mkdir -p "$MKTEMP_BASE" 2>/dev/null || MKTEMP_BASE="${TMPDIR:-/tmp}"
TMP_DIR="$(mktemp -d "$MKTEMP_BASE/exit.XXXXXX")" || {
    echo "[FAIL] exit: mktemp failed under $MKTEMP_BASE"
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_SO="$TMP_DIR/guest_exit.so"
HOST_OBJ="$TMP_DIR/runner_exit.o"
HOST_BIN="$TMP_DIR/runner_exit"
CASE_DIR="$TMP_DIR/cases"
mkdir -p "$CASE_DIR"

# 1. Build x86_64 guest fixture.
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_exit.c" "$GUEST_SO"; then
    echo "[FAIL] exit.compile: failed to build guest_exit.so"
    exit 1
fi

# 2. Syntax-check host runner source (no link required for --compile).
if ! "$CC_BIN" -std=c11 -O2 -Wall -Wextra \
    -I"$REPO_ROOT/include" -I"$INITIAL_DIR" -pthread \
    -c "$SCRIPT_DIR/runner_exit.c" -o "$HOST_OBJ"; then
    echo "[FAIL] exit.compile: host runner compile check failed"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] exit.compile"
    exit 0
fi

# 3. Full run: link against both libweft.so and libweft-engine.so.
LIBWEFT="$BUILD_DIR/libweft.so"
LIBENGINE="$BUILD_DIR/libweft-engine.so"
if [ ! -s "$LIBWEFT" ] || [ ! -s "$LIBENGINE" ]; then
    echo "[FAIL] exit.link: missing $LIBWEFT or $LIBENGINE" >&2
    exit 1
fi

if ! "$CC_BIN" -std=c11 -O2 -Wall -Wextra \
    -I"$REPO_ROOT/include" -I"$INITIAL_DIR" -pthread \
    "$SCRIPT_DIR/runner_exit.c" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" \
    -Wl,--no-as-needed -lweft -lweft-engine -ldl -lpthread \
    -o "$HOST_BIN"; then
    echo "[FAIL] exit.link: failed to link runner_exit" >&2
    exit 1
fi

RUN_ARGS=(--guest "$GUEST_SO" --case-dir "$CASE_DIR")
if [ "$NO_FORK" -eq 1 ]; then
    RUN_ARGS+=(--no-fork)
fi

WEFT_EXIT_CASE_DIR="$CASE_DIR" timeout 120 "$HOST_BIN" "${RUN_ARGS[@]}"
rc=$?
if [ "$rc" -eq 124 ]; then
    echo "[FAIL] exit.timeout: suite exceeded 120s"
    exit 1
fi
exit "$rc"
