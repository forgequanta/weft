#!/usr/bin/env bash
# Dummy suite: host-only compile/run smoke test for the initial test harness.
#
# Usage:
#   run.sh [--compile] [--tamper] [--no-fork]
#
# --compile   compile the fixture only and exit 0
# --tamper    deliberately corrupt an expected value; must output [FAIL] and
#             return non-zero (used by run_all.sh --self-check)
# --no-fork   run assertions without fork isolation (debugging)
#
# Environment:
#   CC               host C compiler (default: cc)
#   EXPECT_OVERRIDE  forwarded to dummy binary to override expected value
#   WEFT_NO_FORK     set to 1 to disable fork isolation

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$INITIAL_DIR/../../build}"

COMPILE_ONLY=0
RUN_ARGS=()

for arg in "$@"; do
    case "$arg" in
        --compile)
            COMPILE_ONLY=1
            ;;
        --tamper|--no-fork)
            RUN_ARGS+=("$arg")
            ;;
        *)
            echo "[FAIL] dummy: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi

CC_BIN="${CC:-cc}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-dummy.XXXXXX")" || {
    echo "[FAIL] dummy.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

BIN="$TMP_DIR/dummy"

if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I "$INITIAL_DIR" \
    "$SCRIPT_DIR/dummy.c" -o "$BIN"; then
    echo "[FAIL] dummy.compile: failed to compile dummy.c"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    TEST_PASS_NAME="dummy.compile"
    echo "[PASS] $TEST_PASS_NAME"
    exit 0
fi

# Keep build dir visible to future suites/examples; dummy itself is host-only.
: "$BUILD_DIR"

DUMMY_TIMEOUT="${WEFT_DUMMY_SUITE_TIMEOUT:-60}"
TIMEOUT_BIN="${TIMEOUT:-timeout}"
if command -v "$TIMEOUT_BIN" >/dev/null 2>&1; then
    "$TIMEOUT_BIN" -k 5 "$DUMMY_TIMEOUT" "$BIN" "${RUN_ARGS[@]}"
    rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo "[FAIL] dummy.timeout: runner timed out after ${DUMMY_TIMEOUT}s"
        exit 1
    fi
else
    "$BIN" "${RUN_ARGS[@]}"
    rc=$?
fi
exit "$rc"
