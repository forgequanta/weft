#!/usr/bin/env bash
# Build (or reuse) the unmodified box64 legacy baseline used by task 2.5.
#
# This builds third_party/box64 out-of-source with LIBBOX64=ON using the
# baseline configuration from task 2.1. It never modifies box64 source files.
#
# Usage:
#   tests/baseline/build_legacy.sh [--force]
#
# Environment:
#   WEFT_BOX64_BUILD_DIR  build directory (default: <repo>/build/box64)
#   WEFT_BOX64_SRC_DIR    box64 source dir (default: <repo>/third_party/box64)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BOX64_SRC="${WEFT_BOX64_SRC_DIR:-$REPO_ROOT/third_party/box64}"
BOX64_BUILD="${WEFT_BOX64_BUILD_DIR:-$REPO_ROOT/build/box64}"
LIBBOX64="$BOX64_BUILD/libbox64.so"

FORCE=0
for arg in "$@"; do
    case "$arg" in
        --force)
            FORCE=1
            ;;
        -h|--help)
            sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "[FAIL] build_legacy: unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ ! -d "$BOX64_SRC" ]; then
    echo "[FAIL] build_legacy: box64 source directory not found: $BOX64_SRC" >&2
    exit 1
fi

if [ "$FORCE" -eq 0 ] && [ -s "$LIBBOX64" ]; then
    echo "[PASS] build_legacy: reusing $LIBBOX64"
    exit 0
fi

mkdir -p "$BOX64_BUILD"

# Baseline build command from tasks.md / docs/spikes/box64-baseline.md.
# -DNOGIT=ON avoids relying on git metadata; CMake may still generate the
# ignored third_party/box64/src/git_head.h file, but no source is modified.
if ! cmake -S "$BOX64_SRC" -B "$BOX64_BUILD" \
    -DLIBBOX64=ON \
    -DLARCH64=ON \
    -DLARCH64_DYNAREC=ON \
    -DNOBOX64=ON \
    -DNOGIT=ON; then
    echo "[FAIL] build_legacy: cmake configure failed" >&2
    exit 1
fi

if ! cmake --build "$BOX64_BUILD" -j"$(nproc)"; then
    echo "[FAIL] build_legacy: cmake build failed" >&2
    exit 1
fi

if [ ! -s "$LIBBOX64" ]; then
    echo "[FAIL] build_legacy: $LIBBOX64 was not produced" >&2
    exit 1
fi

echo "[PASS] build_legacy: built $LIBBOX64"
exit 0
