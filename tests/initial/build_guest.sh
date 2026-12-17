#!/usr/bin/env bash
# Compile a guest shared library for x86_64 using zig's bundled clang.
# Usage: build_guest.sh <source.c> <output.so> [extra zig cc args...]
# Environment: ZIG overrides the zig executable (default: zig).

set -u

usage() {
    echo "Usage: $0 <source.c> <output.so> [extra zig cc args...]" >&2
}

case "${1:-}" in
    -h|--help)
        usage
        exit 0
        ;;
esac

if [ "$#" -lt 2 ]; then
    usage
    exit 2
fi

src="$1"
out="$2"
shift 2

zig_bin="${ZIG:-zig}"

if [ ! -f "$src" ]; then
    echo "[FAIL] build_guest: source file not found: $src" >&2
    exit 2
fi

if ! command -v "$zig_bin" >/dev/null 2>&1; then
    echo "[FAIL] build_guest: zig compiler not found: $zig_bin" >&2
    exit 127
fi

out_dir="$(dirname "$out")"
mkdir -p "$out_dir" || exit 1

"$zig_bin" cc -target x86_64-linux-gnu -shared -fPIC -O2 \
    -o "$out" "$src" "$@"
rc=$?

if [ "$rc" -ne 0 ]; then
    echo "[FAIL] build_guest: compilation failed for $src" >&2
    exit "$rc"
fi

exit 0
