#!/usr/bin/env bash
# Task 2.2 spike: build the independent libweft-engine.so target in box64,
# verify runtime behavior under interpreter and dynarec, and check its exports
# and dynamic dependencies.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

BOX64_BUILD="$ROOT/build/box64"
ENGINE="$ROOT/build/libweft-engine.so"
OUT="$ROOT/build/spikes/engine"

mkdir -p "$OUT"

echo "== [1/5] configure/build box64 weft-engine target =="
cmake -S third_party/box64 -B build/box64 \
    -DLIBBOX64=ON \
    -DWEFT_ENGINE=ON \
    -DLARCH64=ON \
    -DLARCH64_DYNAREC=ON \
    -DNOBOX64=ON \
    -DNOGIT=ON >/dev/null
cmake --build build/box64 --target weft-engine -j"$(nproc)"
if [ ! -s "$ENGINE" ]; then
    echo "[FAIL] $ENGINE was not produced" >&2
    exit 1
fi
echo "[ok] $ENGINE"

echo
echo "== [2/5] export symbol check =="
NM_ALL="$(nm -D --defined-only "$ENGINE")"
printf '%s\n' "$NM_ALL" | sed 's/^/  dynsym: /'
# Exported (GLOBAL/WEAK) defined symbols must be weft_engine_* only.
# box64's in-DSO allocator/dlopen interposers (calloc/free/dlopen/dlsym) are
# emitted as LOCAL (lowercase t) entries in .dynsym by GNU ld after the
# version script localizes them; they are not exported dynamic symbols
# (Bind LOCAL, not in .gnu.hash, not resolvable via dlsym).
SYMS="$(printf '%s\n' "$NM_ALL" | awk '$2 ~ /^[A-Z]/ {print $3}' | grep -v '^$' || true)"
if [ -z "$SYMS" ]; then
    echo "[FAIL] no exported dynamic symbols in $ENGINE" >&2
    exit 1
fi
BAD="$(printf '%s\n' "$SYMS" | grep -v '^weft_engine_' || true)"
LOCAL="$(printf '%s\n' "$NM_ALL" | awk '$2 ~ /^[a-z]/ {print $3}' | grep -v '^$' || true)"
if [ -n "$LOCAL" ]; then
    echo "[info] local (non-exported) .dynsym glue: $(printf '%s' "$LOCAL" | tr '\n' ' ')"
fi
if [ -n "$BAD" ]; then
    echo "[FAIL] unexpected exported symbol(s):" >&2
    printf '%s\n' "$BAD" >&2
    exit 1
fi
# Double-check at ELF level: every non-weft defined symbol has LOCAL binding.
NON_WEFT_BAD="$(readelf --dyn-syms -W "$ENGINE" | awk '
    $1 ~ /^[0-9]+:$/ && $7 != "UND" && $8 != "" &&
    $8 !~ /^weft_engine_/ && $5 != "LOCAL" {print $5, $8}
' || true)"
if [ -n "$NON_WEFT_BAD" ]; then
    echo "[FAIL] non-LOCAL non-weft_engine dynamic symbols:" >&2
    printf '%s\n' "$NON_WEFT_BAD" >&2
    exit 1
fi
echo "[PASS] dynamic exports are weft_engine_* only (remaining dynsym locals are non-exported glue)"

echo
echo "== [3/5] dependency check =="
LDD_OUT="$(ldd "$ENGINE")"
printf '%s\n' "$LDD_OUT" | sed 's/^/  /'
if printf '%s\n' "$LDD_OUT" | grep -E 'libbox64|libnbl|libbox64-shared' >/dev/null; then
    echo "[FAIL] libweft-engine.so depends on a forbidden library" >&2
    exit 1
fi
echo "[PASS] ldd has no libbox64/libnbl dependency"

echo
echo "== [4/5] build guest .so and engine_smoke =="
cat > "$OUT/guest_engine.c" <<'EOF'
int add(int a, int b)
{
    return a + b;
}

const char *hello(void)
{
    return "hello from weft guest";
}
EOF
zig cc -target x86_64-linux-gnu -shared -fPIC -O2 \
    -o "$OUT/libguest_engine.so" "$OUT/guest_engine.c"
file "$OUT/libguest_engine.so" || true

gcc -std=c11 -O2 -Wall -Wextra \
    -I"$ROOT/include" \
    -o "$OUT/engine_smoke" tests/spikes/engine_smoke.c \
    -L"$ROOT/build" -lweft-engine -Wl,-rpath,"$ROOT/build" -ldl

echo
echo "== [5/5] run smoke (interpreter + dynarec) =="
BOX64_LOG="${BOX64_LOG:-0}" "$OUT/engine_smoke" "$OUT/libguest_engine.so" 0
BOX64_LOG="${BOX64_LOG:-0}" "$OUT/engine_smoke" "$OUT/libguest_engine.so" 1
# Also verify a second init/cleanup cycle in the same process.
BOX64_LOG="${BOX64_LOG:-0}" "$OUT/engine_smoke" "$OUT/libguest_engine.so" 1 --repeat

echo
echo "run_engine_smoke: PASS"
