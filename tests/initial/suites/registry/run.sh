#!/usr/bin/env bash
# Symbol resolution hook / registry initial suite (task 4.6).
#
# Usage:
#   run.sh [--compile] [--no-fork]
#
# --compile   build guest fixtures and syntax-check host runner only; prints
#             "[PASS] registry.compile" and exits 0.
# --no-fork   run cases in the parent process (debugging; also WEFT_NO_FORK=1).
#
# Environment:
#   WEFT_BUILD_DIR   build dir with libweft_core.a + libweft-engine.so
#   WEFT_COMPILE_ONLY=1 same as --compile
#   CC               host C compiler (default cc)
#   ZIG              forwarded to build_guest.sh

set -u

LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
CC_BIN="${CC:-cc}"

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
        -h|--help)
            sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "[FAIL] registry: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then
    COMPILE_ONLY=1
fi
if [ "${WEFT_NO_FORK:-0}" = "1" ]; then
    NO_FORK=1
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-registry.XXXXXX")" || {
    echo "[FAIL] registry: mktemp failed under ${TMPDIR:-/tmp}"
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

GUEST_DIR="$TMP_DIR/guests"
mkdir -p "$GUEST_DIR"
HOST_OBJ="$TMP_DIR/registry_runner.o"
HOST_BIN="$TMP_DIR/registry_runner"
PUB_OBJ="$TMP_DIR/public_api_runner.o"
PUB_BIN="$TMP_DIR/public_api_runner"

compile_guest() {
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/$1" "$GUEST_DIR/$2" "${@:3}"; then
        echo "[FAIL] registry.compile: failed to build $1"
        return 1
    fi
    return 0
}

compile_guest guest_registry_main.c libguest_registry_main.so || exit 1
compile_guest guest_registry_lib.c libguest_registry_lib.so || exit 1
compile_guest guest_registry_emu_dep.c libguest_registry_emu_dep.so \
    "-Wl,-soname,libguest_registry_emu_dep.so" || exit 1
compile_guest guest_registry_emu_main.c libguest_registry_emu_main.so \
    "-L$GUEST_DIR" "-l:libguest_registry_emu_dep.so" \
    "-Wl,-rpath,\$ORIGIN" || exit 1
compile_guest guest_registry_missing.c libguest_registry_missing.so "-Wl,-z,lazy" || exit 1
compile_guest guest_registry_hostdata_call.c libguest_registry_hostdata_call.so || exit 1
compile_guest guest_registry_wrapped.c libguest_registry_wrapped.so || exit 1
compile_guest guest_registry_dlsym_hostdata.c libguest_registry_dlsym_hostdata.so || exit 1

if ! "$CC_BIN" -std=c11 -O2 -Wall -Wextra \
    -I"$REPO_ROOT/include" -I"$REPO_ROOT/src" -I"$INITIAL_DIR" \
    -c "$SCRIPT_DIR/registry_runner.c" -o "$HOST_OBJ"; then
    echo "[FAIL] registry.compile: host runner syntax check failed"
    exit 1
fi
if ! "$CC_BIN" -std=c11 -O2 -Wall -Wextra \
    -I"$REPO_ROOT/include" \
    -c "$SCRIPT_DIR/public_api_runner.c" -o "$PUB_OBJ"; then
    echo "[FAIL] registry.compile: public API runner syntax check failed"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] registry.compile"
    exit 0
fi

LIBWEFT_CORE="$BUILD_DIR/libweft_core.a"
LIBENGINE="$BUILD_DIR/libweft-engine.so"
if [ ! -s "$LIBWEFT_CORE" ] || [ ! -s "$LIBENGINE" ]; then
    echo "[FAIL] registry.link: missing $LIBWEFT_CORE or $LIBENGINE" >&2
    exit 1
fi

if ! "$CC_BIN" -std=c11 -O2 -Wall -Wextra \
    -I"$REPO_ROOT/include" -I"$REPO_ROOT/src" -I"$INITIAL_DIR" \
    "$SCRIPT_DIR/registry_runner.c" \
    "$LIBWEFT_CORE" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -Wl,--no-as-needed \
    -lweft-engine -lffi -ldl -lpthread -lm \
    -o "$HOST_BIN"; then
    echo "[FAIL] registry.link: failed to link registry_runner" >&2
    exit 1
fi

RUN_ARGS=(--guests-dir "$GUEST_DIR")
if [ "$NO_FORK" -eq 1 ]; then
    RUN_ARGS+=(--no-fork)
fi

timeout -k 5 120 "$HOST_BIN" "${RUN_ARGS[@]}"
rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] registry.timeout: suite exceeded 120s"
    rc=1
fi
RUNNER_RC="$rc"

LIBWEFT="$BUILD_DIR/libweft.so"
if [ ! -s "$LIBWEFT" ]; then
    echo "[FAIL] registry.link: missing $LIBWEFT" >&2
    exit 1
fi
if ! "$CC_BIN" -std=c11 -O2 -Wall -Wextra \
    -I"$REPO_ROOT/include" \
    "$PUB_OBJ" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -Wl,--no-as-needed \
    -lweft -ldl -lpthread -lm \
    -o "$PUB_BIN"; then
    echo "[FAIL] registry.link: failed to link public_api_runner" >&2
    exit 1
fi
timeout -k 5 60 "$PUB_BIN" --guests-dir "$GUEST_DIR"
rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] registry.public_api.timeout: exceeded 60s"
    exit 1
fi
if [ "$rc" -ne 0 ]; then
    exit "$rc"
fi
exit "$RUNNER_RC"
