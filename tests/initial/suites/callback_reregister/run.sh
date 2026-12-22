#!/usr/bin/env bash
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
CC_BIN="${CC:-cc}"
COMPILE_ONLY=0
for arg in "$@"; do
    case "$arg" in
        --compile) COMPILE_ONLY=1 ;;
        --no-fork) ;;
        *) echo "[FAIL] callback_reregister: unknown argument: $arg" >&2; exit 2 ;;
    esac
done
if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then COMPILE_ONLY=1; fi
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-cbrr.XXXXXX")" || exit 1
trap 'rm -rf "$TMP_DIR"' EXIT INT TERM
GUEST_SO="$TMP_DIR/guest_cb.so"
BIN="$TMP_DIR/host_runner"
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_cb.c" "$GUEST_SO"; then
    echo "[FAIL] callback_reregister.compile: guest build failed"; exit 1
fi
if ! "$CC_BIN" -std=c11 -Wall -Wextra -I "$REPO_ROOT/include" -pthread \
    -c "$SCRIPT_DIR/host_runner.c" -o "$TMP_DIR/host_runner.o"; then
    echo "[FAIL] callback_reregister.compile: host syntax check failed"; exit 1
fi
if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] callback_reregister.compile"; exit 0
fi
if [ ! -f "$BUILD_DIR/libweft.so" ]; then
    echo "[FAIL] callback_reregister.link: missing $BUILD_DIR/libweft.so"; exit 1
fi
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I "$REPO_ROOT/include" -pthread \
    "$SCRIPT_DIR/host_runner.c" -L "$BUILD_DIR" -Wl,--no-as-needed -lweft \
    -Wl,-rpath,"$BUILD_DIR" -lpthread -ldl -o "$BIN"; then
    echo "[FAIL] callback_reregister.link: host link failed"; exit 1
fi
timeout -k 5 90 "$BIN" --guest "$GUEST_SO"
rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] callback_reregister.timeout"; exit 1
fi
exit "$rc"
