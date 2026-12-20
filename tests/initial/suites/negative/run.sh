#!/usr/bin/env bash
# Negative-path suite for Weft (TDD red contract until implemented).
#
# Reuses tests/initial/guest_basic.c as the guest fixture.
#
# Usage:
#   run.sh [--compile] [--no-fork]
#
# --compile   build the x86_64 guest .so and syntax-check host runner only;
#             exits 0 if fixtures are buildable.
# --no-fork   run all host cases in one process (debugging); also read from
#             WEFT_NO_FORK=1.
#
# Full run links/executes host runner against $WEFT_BUILD_DIR/libweft.so and
# fails non-zero while the API is unimplemented (expected red state).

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
            echo "[FAIL] negative: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-negative.XXXXXX")" || {
    echo "[FAIL] negative.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_SO="$TMP_DIR/guest_basic.so"
if ! "$INITIAL_DIR/build_guest.sh" \
    "$INITIAL_DIR/guest_basic.c" "$GUEST_SO"; then
    echo "[FAIL] negative.compile: failed to build guest_basic.so"
    exit 1
fi

HOST_SRC="$SCRIPT_DIR/runner_negative.c"
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 \
    -I"$REPO_ROOT/include" -I"$INITIAL_DIR" \
    -c "$HOST_SRC" -o "$TMP_DIR/runner_negative.o"; then
    echo "[FAIL] negative.compile: host runner syntax check failed"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] negative.compile"
    exit 0
fi

RUNNER="$TMP_DIR/runner_negative"
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 \
    -I"$REPO_ROOT/include" -I"$INITIAL_DIR" \
    "$HOST_SRC" \
    -L"$WEFT_BUILD_DIR" -Wl,-rpath,"$WEFT_BUILD_DIR" \
    -o "$RUNNER" -lweft; then
    echo "[FAIL] negative.build: failed to link host runner against libweft.so in $WEFT_BUILD_DIR"
    exit 1
fi

RUN_ARGS=("$GUEST_SO")
if [ "$NO_FORK" -eq 1 ]; then
    RUN_ARGS+=(--no-fork)
fi

NEG_TIMEOUT="${WEFT_NEGATIVE_SUITE_TIMEOUT:-120}"
if command -v timeout >/dev/null 2>&1; then
    timeout -k 5 "$NEG_TIMEOUT" "$RUNNER" "${RUN_ARGS[@]}"
    rc=$?
else
    "$RUNNER" "${RUN_ARGS[@]}"
    rc=$?
fi
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] negative.timeout: suite runner timed out after ${NEG_TIMEOUT}s"
    exit "$rc"
fi
if [ "$rc" -ne 0 ]; then
    echo "[FAIL] negative.run: runner failed with exit code $rc"
    exit "$rc"
fi
exit 0
