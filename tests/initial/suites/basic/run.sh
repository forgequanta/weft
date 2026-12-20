#!/usr/bin/env bash
# Basic loading/symbol/call suite for Weft (TDD red contract until implemented).
#
# Usage:
#   run.sh [--compile] [--no-fork]
#
# --compile   build the x86_64 guest .so and syntax-check host runner only;
#             exits 0 if fixtures are buildable. Does not require libweft to
#             export the API yet.
# --no-fork   run all host cases in one process (debugging); also read from
#             WEFT_NO_FORK=1.
#
# Full run compiles/links host runner against $WEFT_BUILD_DIR/libweft.so and
# executes each case in a forked child. Before the API is implemented, link or
# runtime failure returns non-zero (expected red state).

set -u

LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
WEFT_BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
CC_BIN="${CC:-cc}"

ENV_NO_FORK="${WEFT_NO_FORK:-}"
if [ "$ENV_NO_FORK" != "" ] && [ "$ENV_NO_FORK" != "0" ]; then
    NO_FORK=1
else
    NO_FORK=0
fi

COMPILE_ONLY=0
for arg in "$@"; do
    case "$arg" in
        --compile)
            COMPILE_ONLY=1
            ;;
        --no-fork)
            NO_FORK=1
            ;;
        *)
            echo "[FAIL] basic: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-basic.XXXXXX")" || {
    echo "[FAIL] basic.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_SO="$TMP_DIR/guest_basic.so"
if ! "$INITIAL_DIR/build_guest.sh" \
    "$INITIAL_DIR/guest_basic.c" "$GUEST_SO"; then
    echo "[FAIL] basic.compile: failed to build guest_basic.so"
    exit 1
fi

# Host runner syntax check in --compile mode; full compile+link below.
HOST_SRC="$SCRIPT_DIR/runner_basic.c"
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 \
    -I"$REPO_ROOT/include" -I"$INITIAL_DIR" \
    -c "$HOST_SRC" -o "$TMP_DIR/runner_basic.o"; then
    echo "[FAIL] basic.compile: host runner syntax check failed"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] basic.compile"
    exit 0
fi

RUNNER="$TMP_DIR/runner_basic"
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 \
    -I"$REPO_ROOT/include" -I"$INITIAL_DIR" \
    "$HOST_SRC" \
    -L"$WEFT_BUILD_DIR" -Wl,-rpath,"$WEFT_BUILD_DIR" \
    -o "$RUNNER" -lweft; then
    echo "[FAIL] basic.build: failed to link host runner against libweft.so in $WEFT_BUILD_DIR"
    exit 1
fi

RUN_ARGS=("$GUEST_SO")
if [ "$NO_FORK" -eq 1 ]; then
    RUN_ARGS+=(--no-fork)
fi

BASIC_TIMEOUT="${WEFT_BASIC_SUITE_TIMEOUT:-120}"
TIMEOUT_BIN="${TIMEOUT:-timeout}"
if command -v "$TIMEOUT_BIN" >/dev/null 2>&1; then
    "$TIMEOUT_BIN" -k 5 "$BASIC_TIMEOUT" "$RUNNER" "${RUN_ARGS[@]}"
    rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo "[FAIL] basic.timeout: runner timed out after ${BASIC_TIMEOUT}s"
        exit 1
    fi
else
    "$RUNNER" "${RUN_ARGS[@]}"
    rc=$?
fi
if [ "$rc" -ne 0 ]; then
    echo "[FAIL] basic.run: runner failed with exit code $rc"
    exit "$rc"
fi
exit 0
