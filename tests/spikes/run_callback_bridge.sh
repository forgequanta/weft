#!/usr/bin/env bash
# Task 2.4 spike: raw host function pointer -> x86 bridge via AddBridge +
# addAlternate, executing scalar callbacks in interpreter and dynarec.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

ENGINE="$ROOT/build/libweft-engine.so"
OUT="$ROOT/build/spikes/callback_bridge"
mkdir -p "$OUT"

echo "== [1/5] configure/build weft-engine =="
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
echo "== [2/5] export / dependency check =="
NM_ALL="$(nm -D --defined-only "$ENGINE")"
GLOBAL_SYMS="$(printf '%s\n' "$NM_ALL" | awk '$2 ~ /^[A-Z]/ {print $3}' | grep -v '^$' || true)"
LOCAL_SYMS="$(printf '%s\n' "$NM_ALL" | awk '$2 ~ /^[a-z]/ {print $3}' | grep -v '^$' || true)"
BAD_GLOBAL="$(printf '%s\n' "$GLOBAL_SYMS" | grep -v '^weft_engine_' || true)"
if [ -n "$LOCAL_SYMS" ]; then
    echo "[info] local non-exported .dynsym glue: $(printf '%s' "$LOCAL_SYMS" | tr '\n' ' ')"
fi
NON_WEFT_BAD="$(readelf --dyn-syms -W "$ENGINE" | awk '
    $1 ~ /^[0-9]+:$/ && $7 != "UND" && $8 != "" &&
    $8 !~ /^weft_engine_/ && $5 != "LOCAL" {print $5, $8}
' || true)"
if [ -n "$BAD_GLOBAL" ] || [ -n "$NON_WEFT_BAD" ]; then
    echo "[FAIL] unexpected exported dynamic symbol(s):" >&2
    printf '%s\n' "$BAD_GLOBAL" "$NON_WEFT_BAD" >&2
    exit 1
fi
echo "[PASS] dynamic exports are weft_engine_* only"
LDD_OUT="$(ldd "$ENGINE")"
if printf '%s\n' "$LDD_OUT" | grep -E 'libbox64|libnbl|libbox64-shared' >/dev/null; then
    echo "[FAIL] forbidden dependency in libweft-engine.so" >&2
    exit 1
fi
echo "[PASS] no libbox64/libnbl dependency"

echo
echo "== [3/5] build guest callback harness and host test =="
cat > "$OUT/guest_cb.c" <<'EOF'
int add(int a, int b)
{
    return a + b;
}

int call_host_scale(int (*fn)(int), int x)
{
    int (*volatile f)(int) = fn;
    return f(x);
}

int call_host_combine(int (*fn)(int, int), int a, int b)
{
    int (*volatile f)(int, int) = fn;
    return f(a, b);
}

double call_host_scale_d(double (*fn)(double), double x)
{
    double (*volatile f)(double) = fn;
    return f(x);
}

double call_host_combine_d(double (*fn)(double, double), double a, double b)
{
    double (*volatile f)(double, double) = fn;
    return f(a, b);
}
EOF
zig cc -target x86_64-linux-gnu -shared -fPIC -O2 \
    -o "$OUT/libguest_cb.so" "$OUT/guest_cb.c"
file "$OUT/libguest_cb.so" || true

gcc -std=c11 -O2 -Wall -Wextra \
    -I"$ROOT/include" \
    -o "$OUT/callback_bridge" tests/spikes/callback_bridge.c \
    -L"$ROOT/build" -lweft-engine -Wl,-rpath,"$ROOT/build" \
    -ldl -lpthread

echo
echo "== [4/5] run callback bridge tests =="
for dyn in 0 1; do
    BOX64_LOG=0 "$OUT/callback_bridge" run "$OUT/libguest_cb.so" "$dyn"
done

echo
echo "== [5/5] raw host pointer without bridge (isolated child) =="
for dyn in 0 1; do
    BOX64_LOG=0 "$OUT/callback_bridge" raw "$OUT/libguest_cb.so" "$dyn"
done

echo
echo "run_callback_bridge: PASS"
