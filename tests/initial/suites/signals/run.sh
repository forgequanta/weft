#!/usr/bin/env bash
# Signals / crash diagnostics suite (host coexistence, conditional restore,
# handler chaining, ucontext and crash diagnostics contracts).
#
# Usage:
#   run.sh [--compile] [--no-fork]
#
# --compile   build the x86_64 guest fixture and syntax-check the host runner
# --no-fork   disable fork isolation (debugging)
#
# Environment:
#   CC             host C compiler (default: cc)
#   WEFT_BUILD_DIR build directory containing libweft.so (default: <repo>/build)
#   WEFT_NO_FORK=1 same as --no-fork
#   WEFT_SIGNALS_SUITE_TIMEOUT  overall runner timeout seconds (default: 120)

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"

COMPILE_ONLY=0
NO_FORK=0
RUN_ARGS=()

for arg in "$@"; do
    case "$arg" in
        --compile)
            COMPILE_ONLY=1
            ;;
        --no-fork)
            NO_FORK=1
            RUN_ARGS+=("--no-fork")
            ;;
        *)
            echo "[FAIL] signals: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi
if [ "${WEFT_NO_FORK:-0}" != "0" ] && [ -n "${WEFT_NO_FORK:-}" ]; then
    NO_FORK=1
    case " ${RUN_ARGS[*]:-} " in
        *" --no-fork "*) ;;
        *) RUN_ARGS+=("--no-fork") ;;
    esac
fi

CC_BIN="${CC:-cc}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-signals.XXXXXX")" || {
    echo "[FAIL] signals.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_SRC="$SCRIPT_DIR/guest_signals.c"
GUEST_SO="$TMP_DIR/guest_signals.so"
HOST_SRC="$SCRIPT_DIR/host_runner.c"
HOST_OBJ="$TMP_DIR/host_runner.o"
RUNNER="$TMP_DIR/host_runner"

if ! "$INITIAL_DIR/build_guest.sh" "$GUEST_SRC" "$GUEST_SO"; then
    echo "[FAIL] signals.compile: failed to build guest_signals.so"
    exit 1
fi

if ! "$CC_BIN" -std=c11 -Wall -Wextra \
    -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
    -c "$HOST_SRC" -o "$HOST_OBJ"; then
    echo "[FAIL] signals.compile: failed to compile host_runner.c"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] signals.compile"
    exit 0
fi

LIBWEFT="$BUILD_DIR/libweft.so"
if [ ! -f "$LIBWEFT" ]; then
    echo "[FAIL] signals.link: libweft.so not found: $LIBWEFT"
    exit 1
fi

if ! "$CC_BIN" -std=c11 -Wall -Wextra \
    -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
    "$HOST_SRC" -L "$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -lweft \
    -o "$RUNNER"; then
    echo "[FAIL] signals.link: failed to link host_runner against $LIBWEFT (weft API not implemented yet?)"
    exit 1
fi

RUN_TIMEOUT="${WEFT_SIGNALS_SUITE_TIMEOUT:-120}"
rc=0
if command -v timeout >/dev/null 2>&1; then
    timeout -k 5 "$RUN_TIMEOUT" "$RUNNER" "$GUEST_SO" "$TMP_DIR" "${RUN_ARGS[@]}"
    rc=$?
else
    "$RUNNER" "$GUEST_SO" "$TMP_DIR" "${RUN_ARGS[@]}"
    rc=$?
fi
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] signals.timeout: suite runner timed out after ${RUN_TIMEOUT}s"
fi
exit "$rc"
