#!/usr/bin/env bash
# ISA suite (task 1.5): deterministic x86_64 guest instruction/ISA tests.
#
# Usage:
#   run.sh [--compile] [--no-fork]
#
#   --compile   compile the x86_64 guest fixture and syntax-check the host
#               runner source (-c), then exit 0 with [PASS] isa.compile
#   --no-fork   accepted for run_all.sh compatibility (cases are isolated)
#
# Environment:
#   WEFT_BUILD_DIR   build directory containing libweft.so (default <repo>/build)
#   CC               host C compiler (default: cc)
#   ZIG              zig compiler passed through to build_guest.sh

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"

COMPILE_ONLY=0
for arg in "$@"; do
    case "$arg" in
        --compile)
            COMPILE_ONLY=1
            ;;
        --no-fork)
            ;;
        *)
            echo "[FAIL] isa: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi

CC_BIN="${CC:-cc}"
GUEST_SRC="$INITIAL_DIR/guest_isa.c"
RUNNER_SRC="$SCRIPT_DIR/isa_runner.c"

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-isa.XXXXXX")" || {
    echo "[FAIL] isa.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM
export TMPDIR="$TMP_DIR"

GUEST_OUT="$TMP_DIR/guest_isa.so"
RUNNER_BIN="$TMP_DIR/isa_runner"

# Probe whether this toolchain can link a shared object with a local-exec TLS
# variable (R_X86_64_TPOFF32).  On x86_64/ELF shared objects this relocation is
# normally rejected; when rejected the guest compiles without that one model
# and the runner reports a documented [SKIP].
TLS_FLAGS=()
cat >"$TMP_DIR/tls_le_probe.c" <<'EOF'
__thread int weft_tls_le __attribute__((tls_model("local-exec"))) = 1;
int weft_tls_le_get(void) { return weft_tls_le; }
EOF
if "$INITIAL_DIR/build_guest.sh" "$TMP_DIR/tls_le_probe.c" \
        "$TMP_DIR/tls_le_probe.so" >/dev/null 2>&1; then
    TLS_FLAGS+=("-DWEFT_TLS_LOCAL_EXEC=1")
fi

# Compile guest with the requested SSE4.2 flag; fall back (and record) if zig
# rejects the flag so fixture discovery stays possible.
GUEST_FLAGS=("${TLS_FLAGS[@]}")
if "$INITIAL_DIR/build_guest.sh" "$GUEST_SRC" "$GUEST_OUT" \
        "${TLS_FLAGS[@]}" -msse4.2 2>"$TMP_DIR/guest.err"; then
    GUEST_FLAGS+=("-msse4.2")
else
    why="$(tr '\n' ' ' <"$TMP_DIR/guest.err" | cut -c1-200)"
    echo "[SKIP] isa.compile_flags: zig rejected -msse4.2 (${why}); retrying without it"
    if ! "$INITIAL_DIR/build_guest.sh" "$GUEST_SRC" "$GUEST_OUT" \
            "${TLS_FLAGS[@]}" 2>"$TMP_DIR/guest.err"; then
        echo "[FAIL] isa.compile: failed to compile $GUEST_SRC"
        cat "$TMP_DIR/guest.err" >&2
        exit 1
    fi
fi

HOST_FLAGS=(-std=c11 -Wall -Wextra -O2 -I"$INITIAL_DIR" -I"$REPO_ROOT/include")

if ! "$CC_BIN" "${HOST_FLAGS[@]}" -c "$RUNNER_SRC" -o "$TMP_DIR/isa_runner.o"; then
    echo "[FAIL] isa.compile: host runner syntax check failed for $RUNNER_SRC"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] isa.compile"
    exit 0
fi

if ! "$CC_BIN" "${HOST_FLAGS[@]}" "$RUNNER_SRC" \
        -L"$BUILD_DIR" -lweft -Wl,-rpath,"$BUILD_DIR" \
        -o "$RUNNER_BIN"; then
    echo "[FAIL] isa.link: failed to link host runner against $BUILD_DIR/libweft.so"
    exit 1
fi

ISA_TIMEOUT="${WEFT_ISA_SUITE_TIMEOUT:-120}"
TIMEOUT_BIN="${TIMEOUT:-timeout}"
if command -v "$TIMEOUT_BIN" >/dev/null 2>&1; then
    "$TIMEOUT_BIN" -k 5 "$ISA_TIMEOUT" "$RUNNER_BIN" "$GUEST_OUT"
    rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo "[FAIL] isa.timeout: runner timed out after ${ISA_TIMEOUT}s"
        exit 1
    fi
else
    "$RUNNER_BIN" "$GUEST_OUT"
    rc=$?
fi
exit "$rc"
