#!/usr/bin/env bash
# Compile-time layout and shared spill-macro guard for LA64 signal frames.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HELPER="$ROOT/third_party/box64/src/dynarec/la64/dynarec_la64_helper.c"
MAP="$ROOT/third_party/box64/src/dynarec/la64/la64_mapping.h"
NEXT="$ROOT/third_party/box64/src/dynarec/la64/la64_next.S"
EPILOG="$ROOT/third_party/box64/src/dynarec/la64/la64_epilog.S"
SIGNALS="$ROOT/third_party/box64/src/libtools/signals.c"
CC_BIN="${CC:-cc}"

grep -q 'static_assert(offsetof(x64emu_t, regs) == 0' "$HELPER"
grep -q 'static_assert(offsetof(x64emu_t, eflags) == 8 \* 16' "$HELPER"
grep -q 'static_assert(offsetof(x64emu_t, ip) == 8 \* 17' "$HELPER"
grep -q '\.macro LA64_SPILL_GUEST_STATE' "$MAP"
grep -q '\.macro LA64_MERGE_AND_STORE_EFLAGS' "$MAP"
grep -q 'LA64_SPILL_GUEST_STATE' "$NEXT"
grep -q 'LA64_STORE_GPRS_TO_EMU' "$EPILOG"
grep -q 'LA64_MERGE_AND_STORE_EFLAGS' "$EPILOG"
grep -q 'la64_next_spill_start' "$NEXT"
grep -q 'la64_next_spill_start' "$SIGNALS"
grep -q 'copyUCTXreg2Emu(emu, up, NULL' "$SIGNALS"
grep -q 'x86mfflag' "$MAP"

# Compile the real box64 headers so the hardcoded LA64_SHARED layout contract
# is actually bound to the C struct offsets, then prove a tampered offset
# fails to compile.
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-la64-offsets.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT INT TERM
cat > "$TMP_DIR/probe.c" <<'EOF'
#include <stdint.h>
#include <stddef.h>
#include "x64emu_private.h"
_Static_assert(offsetof(x64emu_t, regs) == 0, "regs offset");
_Static_assert(offsetof(x64emu_t, eflags) == 8 * 16, "eflags offset");
_Static_assert(offsetof(x64emu_t, ip) == 8 * 17, "ip offset");
int main(void) { return 0; }
EOF
INCLUDES=(
    -I "$ROOT/third_party/box64/src/include"
    -I "$ROOT/third_party/box64/src"
    -I "$ROOT/third_party/box64/src/emu"
    -I "$ROOT/third_party/box64/src/dynarec"
)
"$CC_BIN" -std=gnu11 "${INCLUDES[@]}" -fsyntax-only "$TMP_DIR/probe.c"

sed 's/offsetof(x64emu_t, ip) == 8 \* 17/offsetof(x64emu_t, ip) == 8 * 16/' \
    "$TMP_DIR/probe.c" > "$TMP_DIR/probe_bad.c"
if "$CC_BIN" -std=gnu11 "${INCLUDES[@]}" -fsyntax-only "$TMP_DIR/probe_bad.c" \
    >/dev/null 2>&1; then
    echo "[FAIL] spikes.la64_offsets: tampered offset compiled" >&2
    exit 1
fi
echo "[PASS] spikes.la64_signal_layout_and_spill_guards"
