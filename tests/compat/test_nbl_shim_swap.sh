#!/usr/bin/env bash
# NBL -> Weft generated-shim swap / compat-layer test (task 7.1).
#
# Usage:
#   test_nbl_shim_swap.sh [--compile] [--no-fork] [--tamper]
#
# --compile   build guest fixtures + generated-style shim + compat layer only
# --no-fork   run cases in-process (debugging)
# --tamper    negative self-check: corrupt one generated-wrapper expectation
#             and require the runner to report [FAIL] and exit non-zero.
#
# Environment:
#   WEFT_BUILD_DIR   build dir containing libweft.so (default: <repo>/build)
#   CC               host C compiler (default: cc)
#   ZIG              forwarded to guest build script (default: zig)
#   TMPDIR           temporary root (default: /tmp)

set -u

LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
INITIAL_DIR="$REPO_ROOT/tests/initial"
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
        -h|--help)
            sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "[FAIL] compat: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done
if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi
if [ "${WEFT_NO_FORK:-0}" != "0" ] && [ -n "${WEFT_NO_FORK:-}" ]; then
    NO_FORK=1
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-compat.XXXXXX")" || {
    echo "[FAIL] compat: mktemp failed"
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_DIR="$TMP_DIR/guests"
GEN_DIR="$TMP_DIR/generated"
mkdir -p "$GUEST_DIR" "$GEN_DIR"

compile_guest() {
    local src="$1" out="$2"
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/$src" "$GUEST_DIR/$out"; then
        echo "[FAIL] compat.compile: failed to build guest $src"
        return 1
    fi
    return 0
}

compile_guest guest_shim.c guest_shim.so || exit 1
compile_guest guest_hostbridge.c guest_hostbridge.so || exit 1
compile_guest guest_req_hostsym.c guest_req_hostsym.so || exit 1

if ! python3 "$SCRIPT_DIR/gen_fixture_shim.py" \
    --api "$SCRIPT_DIR/fixture_api.json" --out "$GEN_DIR"; then
    echo "[FAIL] compat.compile: fixture shim generation failed"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 0 ] && [ ! -s "$BUILD_DIR/libweft.so" ]; then
    echo "[FAIL] compat.host_link: missing $BUILD_DIR/libweft.so"
    exit 1
fi

# Generated-style shim wrappers + Weft-backed NBL runtime adapter.
SHIM_RUNNER="$TMP_DIR/runner_shim"
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 \
    -I"$REPO_ROOT/include" \
    -I"$REPO_ROOT/compat" \
    -I"$SCRIPT_DIR" \
    "$SCRIPT_DIR/runner_shim.c" \
    "$GEN_DIR/shim_fixture.c" \
    "$REPO_ROOT/compat/weft_nbl_runtime.c" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -Wl,--no-as-needed \
    -lweft -ldl -lpthread -lm \
    -o "$SHIM_RUNNER"; then
    echo "[FAIL] compat.compile: failed to build generated-shim runner"
    exit 1
fi

# Optional Nbl-style compat layer as an independent shared module.
COMPAT_LIB="$TMP_DIR/libweft-nbl-compat.so"
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -fPIC -shared \
    -I"$REPO_ROOT/include" -I"$REPO_ROOT/compat" \
    "$REPO_ROOT/compat/nbl_compat/nbl_compat.c" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -Wl,--no-as-needed \
    -lweft -ldl -lpthread \
    -o "$COMPAT_LIB"; then
    echo "[FAIL] compat.compile: failed to build libweft-nbl-compat.so"
    exit 1
fi

COMPAT_RUNNER="$TMP_DIR/runner_compat"
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 \
    -I"$REPO_ROOT/include" -I"$REPO_ROOT/compat" -I"$SCRIPT_DIR" \
    "$SCRIPT_DIR/runner_compat.c" \
    -L"$TMP_DIR" -Wl,-rpath,"$TMP_DIR" -Wl,--no-as-needed \
    -lweft-nbl-compat \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" \
    -lweft -ldl -lpthread -lm \
    -o "$COMPAT_RUNNER"; then
    echo "[FAIL] compat.compile: failed to build compat-layer runner"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] compat.compile"
    exit 0
fi

RUN_ARGS=()
if [ "$NO_FORK" -eq 1 ]; then
    RUN_ARGS+=(--no-fork)
fi

SHIM_ENV=(env)
SHIM_ENV+=("WEFT_NBL_LIB_PATH=$GUEST_DIR/guest_shim.so")
SHIM_ENV+=("BE_LIB_PATH=$GUEST_DIR/guest_shim.so")
SHIM_ENV+=("WEFT_NBL_LIBRARY_PATH=$GUEST_DIR")

if [ "$TAMPER" -eq 1 ]; then
    set +e
    OUT="$("${SHIM_ENV[@]}" WEFT_COMPAT_TAMPER=1 \
        timeout 120 "$SHIM_RUNNER" "${RUN_ARGS[@]}" 2>&1)"
    rc=$?
    set -e
    printf '%s\n' "$OUT"
    if [ "$rc" -ne 0 ] && printf '%s\n' "$OUT" | grep -q '\[FAIL\]'; then
        echo "[PASS] compat.tamper_detected"
        exit 0
    fi
    echo "[FAIL] compat.tamper: corrupted expectation was not detected (rc=$rc)"
    exit 1
fi

timeout 120 "${SHIM_ENV[@]}" "$SHIM_RUNNER" "${RUN_ARGS[@]}"
rc=$?
if [ "$rc" -eq 124 ]; then
    echo "[FAIL] compat.shim: timed out"
    exit 1
fi
if [ "$rc" -ne 0 ]; then
    echo "[FAIL] compat.shim: runner failed with exit code $rc"
    exit "$rc"
fi

timeout 120 "$COMPAT_RUNNER" --guest-dir "$GUEST_DIR" "${RUN_ARGS[@]}"
rc=$?
if [ "$rc" -eq 124 ]; then
    echo "[FAIL] compat.nbl_compat: timed out"
    exit 1
fi
if [ "$rc" -ne 0 ]; then
    echo "[FAIL] compat.nbl_compat: runner failed with exit code $rc"
    exit "$rc"
fi
exit 0
