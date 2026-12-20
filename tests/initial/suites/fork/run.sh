#!/usr/bin/env bash
# Fork/zygote initial suite (task 6.5a).
#
# Usage:
#   run.sh [--compile] [--no-fork]
#
# --compile   build the x86_64 guest library and syntax-check the host runner
#             source, then exit 0.
# --no-fork   run all cases in-process without per-case fork isolation (debug).
#
# Environment:
#   WEFT_BUILD_DIR  build directory containing libweft.so (default: <repo>/build)
#   WEFT_NO_FORK    set to 1 to imply --no-fork
#   CC              host C compiler (default: cc)
#   ZIG             forwarded to tests/initial/build_guest.sh

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"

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
        *)
            echo "[FAIL] fork: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi

if [ "${WEFT_NO_FORK:-0}" != "0" ] && [ "${WEFT_NO_FORK:-0}" != "" ]; then
    NO_FORK=1
fi

CC_BIN="${CC:-cc}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-fork.XXXXXX")" || {
    echo "[FAIL] fork.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_SO="$TMP_DIR/libguest_fork.so"
DUMMY_SO="$TMP_DIR/libguest_atfork_dummy.so"
HOST_OBJ="$TMP_DIR/fork_runner.o"
HOST_BIN="$TMP_DIR/fork_runner"

if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_fork.c" "$GUEST_SO"; then
    echo "[FAIL] fork.compile: guest library compilation failed"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_atfork_dummy.c" "$DUMMY_SO"; then
    echo "[FAIL] fork.compile: dummy atfork library compilation failed"
    exit 1
fi

if ! "$CC_BIN" -std=c11 -Wall -Wextra \
    -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
    -c "$SCRIPT_DIR/fork_runner.c" -o "$HOST_OBJ"; then
    echo "[FAIL] fork.compile: host runner syntax check failed"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] fork.compile"
    exit 0
fi

if [ ! -f "$BUILD_DIR/libweft.so" ]; then
    echo "[FAIL] fork.link: $BUILD_DIR/libweft.so not found"
    exit 1
fi

if ! "$CC_BIN" "$HOST_OBJ" \
    -Wl,--export-dynamic -L "$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -lweft \
    -ldl -pthread \
    -o "$HOST_BIN"; then
    echo "[FAIL] fork.link: failed to link host runner against $BUILD_DIR/libweft.so"
    exit 1
fi

RUN_ARGS=(--guest "$GUEST_SO" --dummy "$DUMMY_SO")
if [ "$NO_FORK" -eq 1 ]; then
    RUN_ARGS+=(--no-fork)
fi

TIMEOUT_BIN="${TIMEOUT:-timeout}"
if command -v "$TIMEOUT_BIN" >/dev/null 2>&1; then
    "$TIMEOUT_BIN" -k 5 75 "$HOST_BIN" "${RUN_ARGS[@]}"
    rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo "[FAIL] fork.timeout: runner timed out after 75s"
        exit 1
    fi
else
    "$HOST_BIN" "${RUN_ARGS[@]}"
    rc=$?
fi

exit "$rc"
