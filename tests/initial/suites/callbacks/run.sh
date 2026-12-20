#!/usr/bin/env bash
# Callback/host-bridge initial suite (task 4.3, red contract).
#
# Usage:
#   run.sh [--compile] [--no-fork] [--tamper]
#
# --compile   build guest fixture and syntax-check host runner only
# --no-fork   run cases in-process instead of fork-isolated children
# --tamper    negative self-check: deliberately corrupt one expectation
#             (must report [FAIL] and exit non-zero)
#
# Environment:
#   CC             host C compiler (default: cc)
#   ZIG            zig compiler forwarded to build_guest.sh
#   WEFT_BUILD_DIR build directory containing libweft.so (default: <repo>/build)
#   WEFT_NO_FORK   set to 1 to disable fork isolation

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
        *)
            echo "[FAIL] callbacks: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done
if [ "$TAMPER" -eq 1 ]; then
    export WEFT_CALLBACKS_TAMPER=1
fi

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi

if [ "${WEFT_NO_FORK:-0}" != "0" ] && [ -n "${WEFT_NO_FORK:-}" ]; then
    NO_FORK=1
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-callbacks.XXXXXX")" || {
    echo "[FAIL] callbacks.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_SO="$TMP_DIR/guest_cb.so"
RUNNER_BIN="$TMP_DIR/callbacks_runner"

compile_guest() {
    if ! "$INITIAL_DIR/build_guest.sh" \
        "$INITIAL_DIR/guest_cb.c" "$GUEST_SO" -pthread; then
        echo "[FAIL] callbacks.compile: failed to build guest_cb.c"
        return 1
    fi
    return 0
}

compile_host_object() {
    if ! ( cd "$REPO_ROOT" && \
        "$CC_BIN" -std=c11 -Wall -Wextra -Iinclude -c \
            "$SCRIPT_DIR/runner.c" -o "$TMP_DIR/runner.o" ); then
        echo "[FAIL] callbacks.compile: host runner syntax check failed"
        return 1
    fi
    return 0
}

if ! compile_guest; then
    exit 1
fi
if ! compile_host_object; then
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] callbacks.compile"
    exit 0
fi

if [ ! -f "$BUILD_DIR/libweft.so" ]; then
    echo "[FAIL] callbacks.host_link: missing $BUILD_DIR/libweft.so"
    exit 1
fi

if ! ( cd "$REPO_ROOT" && \
    "$CC_BIN" -std=c11 -Wall -Wextra -O2 -Iinclude \
        "$SCRIPT_DIR/runner.c" \
        -L "$BUILD_DIR" -Wl,--no-as-needed -lweft \
        -Wl,-rpath,"$BUILD_DIR" \
        -lpthread -lm -ldl \
        -o "$RUNNER_BIN" ); then
    echo "[FAIL] callbacks.host_link: failed to link runner against libweft.so"
    exit 1
fi

RUN_ARGS=(--guest "$GUEST_SO")
if [ "$NO_FORK" -eq 1 ]; then
    RUN_ARGS+=(--no-fork)
fi

CALLBACKS_TIMEOUT="${WEFT_CALLBACKS_SUITE_TIMEOUT:-120}"
TIMEOUT_BIN="${TIMEOUT:-timeout}"
if command -v "$TIMEOUT_BIN" >/dev/null 2>&1; then
    "$TIMEOUT_BIN" -k 5 "$CALLBACKS_TIMEOUT" "$RUNNER_BIN" "${RUN_ARGS[@]}"
    rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo "[FAIL] callbacks.timeout: runner timed out after ${CALLBACKS_TIMEOUT}s"
        exit 1
    fi
else
    "$RUNNER_BIN" "${RUN_ARGS[@]}"
    rc=$?
fi
exit "$rc"
