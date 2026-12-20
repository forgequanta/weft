#!/usr/bin/env bash
# Memory-boundary / guest-allocator initial suite (task 6.4a, TDD red).
#
# Usage:
#   run.sh [--compile] [--no-fork]
#
# --compile   compile the x86_64 guest fixture and syntax-check the host
#             runner, then print [PASS] memory.compile and return 0
# --no-fork   run host cases in-process (debugging); fatal illegal-address
#             probes still run in an isolated child process
#
# Environment:
#   WEFT_BUILD_DIR   build directory containing libweft.so (default: <repo>/build)
#   WEFT_NO_FORK=1   same as --no-fork
#   WEFT_COMPILE_ONLY=1 same as --compile
#   CC               host C compiler (default: cc)
#   ZIG              zig used by build_guest.sh

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"

CC_BIN="${CC:-cc}"
COMPILE_ONLY=0
HOST_ARGS=()

for arg in "$@"; do
    case "$arg" in
        --compile)
            COMPILE_ONLY=1
            ;;
        --no-fork)
            HOST_ARGS+=("--no-fork")
            ;;
        -h|--help)
            echo "Usage: $0 [--compile] [--no-fork]"
            exit 0
            ;;
        *)
            echo "[FAIL] memory.args: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi
if [ "${WEFT_NO_FORK:-0}" = "1" ]; then
    case " ${HOST_ARGS[*]:-} " in
        *" --no-fork "*) ;;
        *) HOST_ARGS+=("--no-fork") ;;
    esac
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-memory.XXXXXX")" || {
    echo "[FAIL] memory.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM
export TMPDIR="$TMP_DIR"

GUEST_SO="$TMP_DIR/guest_memory.so"
HOST_SRC="$SCRIPT_DIR/host_memory.c"
HOST_OBJ="$TMP_DIR/host_memory.o"
HOST_BIN="$TMP_DIR/host_memory"

if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_memory.c" "$GUEST_SO"; then
    echo "[FAIL] memory.compile_guest: failed to build guest_memory.so"
    exit 1
fi

# Host syntax check/compile (same flag style as the suite contract).
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I "$REPO_ROOT/include" \
    -c "$HOST_SRC" -o "$HOST_OBJ"; then
    echo "[FAIL] memory.compile_host: failed to compile host_memory.c"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] memory.compile"
    exit 0
fi

LIBWEFT="$BUILD_DIR/libweft.so"
if [ ! -f "$LIBWEFT" ]; then
    echo "[FAIL] memory.link: missing $LIBWEFT (build the project first)"
    exit 1
fi

if ! "$CC_BIN" -std=c11 -O2 "$HOST_OBJ" \
    -Wl,--no-as-needed "$LIBWEFT" \
    -Wl,-rpath,"$BUILD_DIR" -ldl -lpthread -lm \
    -o "$HOST_BIN"; then
    echo "[FAIL] memory.link: failed to link host runner against $LIBWEFT"
    exit 1
fi

if [ "${#HOST_ARGS[@]}" -gt 0 ]; then
    timeout --kill-after=5s 120s "$HOST_BIN" --guest "$GUEST_SO" "${HOST_ARGS[@]}"
else
    timeout --kill-after=5s 120s "$HOST_BIN" --guest "$GUEST_SO"
fi
rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] memory.timeout: suite exceeded 120s timeout"
fi
exit "$rc"
