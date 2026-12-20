#!/usr/bin/env bash
# Threads/TLS initial suite (task 6.2a, red until runtime thread/TLS support).
#
# Usage:
#   run.sh [--compile] [--no-fork]
#
# --compile   build the x86_64 guest .so and syntax-check the host runner only
# --no-fork   run host cases without fork isolation (debugging)
#
# Environment:
#   WEFT_BUILD_DIR   build dir containing libweft.so (default: <repo>/build)
#   CC               host C compiler (default: cc)
#   ZIG              zig compiler (forwarded to build_guest.sh)

set -u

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
            sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "[FAIL] threads: unknown argument: $arg" >&2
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

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-threads.XXXXXX")" || {
    echo "[FAIL] threads: mktemp failed under ${TMPDIR:-/tmp}"
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_SO="$TMP_DIR/guest_threads.so"
GUEST_CB_SO="$TMP_DIR/guest_callbacks.so"
GUEST_SLOW_INIT_SO="$TMP_DIR/guest_slow_init.so"
HOST_OBJ="$TMP_DIR/host_threads.o"
HOST_BIN="$TMP_DIR/host_threads"

# 1. Build x86_64 guest fixture (needs pthread symbols).
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_threads.c" "$GUEST_SO" \
    -pthread -Wl,--no-as-needed -lpthread; then
    echo "[FAIL] threads.compile: failed to build guest_threads.so"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_callbacks.c" "$GUEST_CB_SO" \
    -pthread -Wl,--no-as-needed -lpthread; then
    echo "[FAIL] threads.compile: failed to build guest_callbacks.so"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_slow_init.c" "$GUEST_SLOW_INIT_SO" \
    -pthread -Wl,--no-as-needed -lpthread; then
    echo "[FAIL] threads.compile: failed to build guest_slow_init.so"
    exit 1
fi

# 2. Syntax-check host runner source (no libweft link required).
if ! "$CC_BIN" -std=c11 -Wall -Wextra -I "$REPO_ROOT/include" -pthread \
    -c "$SCRIPT_DIR/host_threads.c" -o "$HOST_OBJ"; then
    echo "[FAIL] threads.compile: failed to compile host_threads.c"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] threads.compile"
    exit 0
fi

# 3. Full run: link host runner against libweft.so.
LIBWEFT="$BUILD_DIR/libweft.so"
if [ ! -f "$LIBWEFT" ]; then
    echo "[FAIL] threads.link: libweft.so not found at $LIBWEFT"
    exit 1
fi

if ! "$CC_BIN" -std=c11 -Wall -Wextra -I "$REPO_ROOT/include" -pthread \
    "$SCRIPT_DIR/host_threads.c" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -lweft -ldl -pthread \
    -o "$HOST_BIN"; then
    echo "[FAIL] threads.link: failed to link host runner against $LIBWEFT"
    exit 1
fi

RUN_ARGS=()
if [ "$NO_FORK" -eq 1 ]; then
    RUN_ARGS+=(--no-fork)
fi

export WEFT_THREADS_GUEST_SO="$GUEST_SO"
export WEFT_THREADS_GUEST_CB_SO="$GUEST_CB_SO"
export WEFT_THREADS_GUEST_SLOW_INIT_SO="$GUEST_SLOW_INIT_SO"
timeout -k 5 180 "$HOST_BIN" --guest "$GUEST_SO" "${RUN_ARGS[@]}"
rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] threads.timeout: host runner exceeded 180s"
    exit 1
fi
exit "$rc"
