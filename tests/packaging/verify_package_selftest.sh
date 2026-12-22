#!/usr/bin/env bash
# Negative/positive acceptance fixture for packaging/verify_package.sh
# --check-artifacts: verifies the exact 16 public libweft exports, the explicit
# internal engine export allowlist (membership + missing-symbol checks, not a
# hardcoded count), allowed engine local glue, rejection of my_*/my32_* and
# unauthorized LOCAL/global symbols, and rejection of forbidden DT_NEEDED/ldd
# dependencies.
#
# All fake libraries are compiled under a mktemp directory cleaned on exit.

set -euo pipefail
LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
VERIFY="$REPO_ROOT/packaging/verify_package.sh"
REAL_NM="$(command -v nm)"

[ -x "$VERIFY" ] || { echo "[FAIL] selftest: missing $VERIFY" >&2; exit 1; }

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-pkg-selftest.XXXXXX")"
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

PASS_COUNT=0
pass() {
    echo "[PASS] selftest: $*"
    PASS_COUNT=$((PASS_COUNT + 1))
}
fail() {
    echo "[FAIL] selftest: $*" >&2
    exit 1
}

WEFT_SYMBOLS=(
    weft_load weft_unload weft_dlopen weft_dlclose weft_dlsym
    weft_dlsym_with_signature weft_method_stub weft_dlinfo weft_dlerror
    weft_register_hostfunc weft_register_hostfunc_with_callback
    weft_register_hostfunc_with_callback_arg
    weft_register_hostfunc_with_vaargs_policy weft_register_hostdata
    weft_unregister_hostfunc weft_handle_signal
)
ENGINE_SYMBOLS=(
    weft_engine_init weft_engine_cleanup weft_engine_dlopen
    weft_engine_dlsym weft_engine_dlclose weft_engine_dlinfo
    weft_engine_dlerror weft_engine_call weft_engine_make_callback_bridge
    weft_engine_set_symbol_resolver weft_engine_handle_signal
    weft_engine_set_callback_dispatcher
    weft_engine_invalidate_callback_bridge weft_engine_exec_main
)

EMIT_SRC="$TMP_DIR/symbols.c"
ENGINE_MAP="$TMP_DIR/engine.map"
cat > "$ENGINE_MAP" <<'EOF'
{
    global:
        weft_engine_*;
    local:
        *;
};
EOF

emit_symbols_c() {
    local out="$1"
    shift
    : > "$out"
    local sym
    for sym in "$@"; do
        printf 'int %s(void) { return 0; }\n' "$sym" >> "$out"
    done
}

compile_so() {
    local out="$1" src="$2" map="${3:-}"
    if [ -n "$map" ]; then
        cc -shared -fPIC -O2 "$src" -Wl,--version-script="$map" -o "$out"
    else
        cc -shared -fPIC -O2 "$src" -o "$out"
    fi
}

mkdir -p "$TMP_DIR/pos"
emit_symbols_c "$EMIT_SRC" "${WEFT_SYMBOLS[@]}"
compile_so "$TMP_DIR/pos/libweft.so" "$EMIT_SRC" "$REPO_ROOT/weft.map"
emit_symbols_c "$TMP_DIR/engine_pos.c" "${ENGINE_SYMBOLS[@]}"
compile_so "$TMP_DIR/pos/libweft-engine.so" "$TMP_DIR/engine_pos.c" "$ENGINE_MAP"

# weft.map must be an explicit whitelist (no wildcard auto-export).
emit_symbols_c "$TMP_DIR/weft_maptest.c" "${WEFT_SYMBOLS[@]}" weft_extra_leak
compile_so "$TMP_DIR/map_exact.so" "$TMP_DIR/weft_maptest.c" "$REPO_ROOT/weft.map"
if nm -D --defined-only --format=posix "$TMP_DIR/map_exact.so" \
    | awk '{print $1}' | grep -qx 'weft_extra_leak'; then
    fail "weft.map wildcard allowed extra symbol weft_extra_leak"
fi
if [ "$(nm -D --defined-only --format=posix "$TMP_DIR/map_exact.so" | grep -c .)" -ne 16 ]; then
    fail "weft.map did not export exactly 16 public symbols"
fi
pass "weft.map exports exactly the 16 public weft_* symbols (extra weft_extra_leak hidden)"

# The engine export policy must be an explicit allowlist (no wildcard). The
# exact membership is checked by the positive/negative artifact fixtures below.
if grep -qE '^ENGINE_(REQUIRED|ALLOWED)_EXPORTS=.*\*' "$VERIFY"; then
    fail "engine export allowlist contains a wildcard"
fi
pass "engine export allowlist is explicit (no wildcard entries)"

expect_pass() {
    local name="$1" weft="$2" engine="$3"
    local out
    if out="$("$VERIFY" --check-artifacts "$weft" "$engine" 2>&1)"; then
        :
    else
        printf '%s\n' "$out" >&2
        fail "$name: expected PASS, got non-zero exit"
    fi
    printf '%s\n' "$out" | grep -q '\[PASS\]' \
        || { printf '%s\n' "$out" >&2; fail "$name: missing [PASS] output"; }
    printf '%s\n' "$out" > "$TMP_DIR/last_pass.log"
    pass "$name accepted"
}

expect_pass_fake_engine_nm() {
    local name="$1" weft="$2" engine="$3" listing="$4" pattern="$5"
    local out
    if out="$(FAKE_NM_ENGINE="$listing" PATH="$FAKE_BIN:$PATH" \
        "$VERIFY" --check-artifacts "$weft" "$engine" 2>&1)"; then
        :
    else
        printf '%s\n' "$out" >&2
        fail "$name: expected PASS with fake nm listing"
    fi
    printf '%s\n' "$out" | grep -q -- "$pattern" \
        || { printf '%s\n' "$out" >&2; fail "$name: missing expected proof '$pattern'"; }
    pass "$name accepted"
}

expect_fail() {
    local name="$1" pattern="$2" weft="$3" engine="$4"
    local fake_mode="${5:-}" fake_listing="${6:-}"
    local out rc
    set +e
    if [ "$fake_mode" = "engine" ]; then
        out="$(FAKE_NM_ENGINE="$fake_listing" PATH="$FAKE_BIN:$PATH" \
            "$VERIFY" --check-artifacts "$weft" "$engine" 2>&1)"
        rc=$?
    elif [ "$fake_mode" = "weft" ]; then
        out="$(FAKE_NM_LIBWEFT="$fake_listing" PATH="$FAKE_BIN:$PATH" \
            "$VERIFY" --check-artifacts "$weft" "$engine" 2>&1)"
        rc=$?
    else
        out="$("$VERIFY" --check-artifacts "$weft" "$engine" 2>&1)"
        rc=$?
    fi
    set -e
    if [ "$rc" -eq 0 ]; then
        printf '%s\n' "$out" >&2
        fail "$name: expected non-zero exit, got 0"
    fi
    if ! printf '%s\n' "$out" | grep -q -- "$pattern"; then
        printf '%s\n' "$out" >&2
        fail "$name: missing expected diagnostic pattern: $pattern"
    fi
    pass "$name rejected (exit $rc, diagnostic: $pattern)"
}

# ---------------------------------------------------------------------------
# Real nm against fake shared objects.
# ---------------------------------------------------------------------------
expect_pass "positive fake artifacts (explicit engine allowlist, no local glue)" \
    "$TMP_DIR/pos/libweft.so" "$TMP_DIR/pos/libweft-engine.so"
grep -q 'weft_engine_set_callback_dispatcher' "$TMP_DIR/last_pass.log" \
    || fail "positive proof omitted weft_engine_set_callback_dispatcher"
grep -q 'weft_engine_invalidate_callback_bridge' "$TMP_DIR/last_pass.log" \
    || fail "positive proof omitted weft_engine_invalidate_callback_bridge"

# RPATH/RUNPATH must be exactly $ORIGIN per colon-separated item.
cc -shared -fPIC -O2 "$TMP_DIR/engine_pos.c" \
    -Wl,--version-script="$ENGINE_MAP" \
    -Wl,-rpath,'$ORIGIN' \
    -o "$TMP_DIR/engine_origin_ok.so"
expect_pass "engine exact \$ORIGIN RUNPATH" \
    "$TMP_DIR/pos/libweft.so" "$TMP_DIR/engine_origin_ok.so"
for bad_rpath in '/tmp:$ORIGIN' '$ORIGIN/../evil'; do
    bad_tag="$(printf '%s' "$bad_rpath" | tr '/:$.' '_____')"
    cc -shared -fPIC -O2 "$TMP_DIR/engine_pos.c" \
        -Wl,--version-script="$ENGINE_MAP" \
        "-Wl,-rpath,$bad_rpath" \
        -o "$TMP_DIR/engine_bad_rpath_${bad_tag}.so"
    expect_fail "engine non-exact RPATH/RUNPATH $bad_rpath" \
        "RPATH/RUNPATH entry not exactly" \
        "$TMP_DIR/pos/libweft.so" "$TMP_DIR/engine_bad_rpath_${bad_tag}.so"
done

# weft-exec artifact checks: NEEDED whitelist + exact $ORIGIN DT_RPATH.
cat > "$TMP_DIR/exec_main.c" <<'EOF'
int main(void) { return 0; }
EOF
cc -O2 "$TMP_DIR/exec_main.c" \
    -L "$TMP_DIR/pos" -Wl,--no-as-needed -l:libweft-engine.so \
    -Wl,--disable-new-dtags -Wl,-rpath,'$ORIGIN' \
    -o "$TMP_DIR/pos/weft-exec"
if out="$("$VERIFY" --check-artifacts "$TMP_DIR/pos/libweft.so" \
    "$TMP_DIR/pos/libweft-engine.so" "$TMP_DIR/pos/weft-exec" 2>&1)"; then
    printf '%s\n' "$out" | grep -q 'weft-exec NEEDED/RPATH=ok' \
        || fail "positive weft-exec fixture missing proof line"
    pass "weft-exec exact NEEDED/RPATH accepted"
else
    printf '%s\n' "$out" >&2
    fail "positive weft-exec fixture rejected"
fi

cc -O2 "$TMP_DIR/exec_main.c" \
    -L "$TMP_DIR/pos" -Wl,--no-as-needed -l:libweft-engine.so \
    -Wl,--disable-new-dtags -Wl,-rpath,'$ORIGIN:/home/build/weft' \
    -o "$TMP_DIR/weft-exec_bad_rpath"
set +e
out="$("$VERIFY" --check-artifacts "$TMP_DIR/pos/libweft.so" \
    "$TMP_DIR/pos/libweft-engine.so" "$TMP_DIR/weft-exec_bad_rpath" 2>&1)"
rc=$?
set -e
[ "$rc" -ne 0 ] || { printf '%s\n' "$out" >&2; fail "weft-exec build-dir RPATH accepted"; }
printf '%s\n' "$out" | grep -q 'RPATH entry not exactly' \
    || { printf '%s\n' "$out" >&2; fail "weft-exec bad RPATH diagnostic missing"; }
pass "weft-exec build-dir RPATH rejected (exit $rc)"

# DT_RUNPATH (even with exactly $ORIGIN) is rejected: it would let
# LD_LIBRARY_PATH hijack libweft-engine.so before $ORIGIN.
cc -O2 "$TMP_DIR/exec_main.c" \
    -L "$TMP_DIR/pos" -Wl,--no-as-needed -l:libweft-engine.so \
    -Wl,--enable-new-dtags -Wl,-rpath,'$ORIGIN' \
    -o "$TMP_DIR/weft-exec_runpath"
set +e
out="$("$VERIFY" --check-artifacts "$TMP_DIR/pos/libweft.so" \
    "$TMP_DIR/pos/libweft-engine.so" "$TMP_DIR/weft-exec_runpath" 2>&1)"
rc=$?
set -e
[ "$rc" -ne 0 ] || { printf '%s\n' "$out" >&2; fail "weft-exec DT_RUNPATH accepted"; }
printf '%s\n' "$out" | grep -q 'DT_RUNPATH' \
    || { printf '%s\n' "$out" >&2; fail "weft-exec DT_RUNPATH diagnostic missing"; }
pass "weft-exec DT_RUNPATH rejected (exit $rc)"

# A missing weft-exec payload artifact must be rejected by the artifact check.
set +e
out="$("$VERIFY" --check-artifacts "$TMP_DIR/pos/libweft.so" \
    "$TMP_DIR/pos/libweft-engine.so" "$TMP_DIR/missing/weft-exec" 2>&1)"
rc=$?
set -e
[ "$rc" -ne 0 ] || { printf '%s\n' "$out" >&2; fail "missing weft-exec payload accepted"; }
printf '%s\n' "$out" | grep -q 'missing weft-exec' \
    || { printf '%s\n' "$out" >&2; fail "missing weft-exec diagnostic missing"; }
pass "weft-exec missing payload rejected (exit $rc)"

cc -O2 "$TMP_DIR/exec_main.c" \
    -L "$TMP_DIR/pos" -Wl,--no-as-needed -l:libweft-engine.so -lm \
    -Wl,--disable-new-dtags -Wl,-rpath,'$ORIGIN' \
    -o "$TMP_DIR/weft-exec_bad_needed"
set +e
out="$("$VERIFY" --check-artifacts "$TMP_DIR/pos/libweft.so" \
    "$TMP_DIR/pos/libweft-engine.so" "$TMP_DIR/weft-exec_bad_needed" 2>&1)"
rc=$?
set -e
[ "$rc" -ne 0 ] || { printf '%s\n' "$out" >&2; fail "weft-exec extra NEEDED accepted"; }
printf '%s\n' "$out" | grep -q 'unexpected DT_NEEDED' \
    || { printf '%s\n' "$out" >&2; fail "weft-exec bad NEEDED diagnostic missing"; }
pass "weft-exec unexpected NEEDED rejected (exit $rc)"

# Missing required engine exports (including the two previously unlisted).
for omit in weft_engine_set_callback_dispatcher weft_engine_invalidate_callback_bridge; do
    emit_symbols_c "$TMP_DIR/eng_minus.c" \
        $(for s in "${ENGINE_SYMBOLS[@]}"; do [ "$s" = "$omit" ] || printf '%s ' "$s"; done)
    compile_so "$TMP_DIR/engine_missing_$omit.so" "$TMP_DIR/eng_minus.c" "$ENGINE_MAP"
    expect_fail "engine missing $omit" \
        "missing expected export $omit" \
        "$TMP_DIR/pos/libweft.so" "$TMP_DIR/engine_missing_$omit.so"
done

# Extra global/weak symbols.
emit_symbols_c "$TMP_DIR/eng_extra_global.c" "${ENGINE_SYMBOLS[@]}" weft_engine_extra
compile_so "$TMP_DIR/engine_extra_global.so" "$TMP_DIR/eng_extra_global.c" "$ENGINE_MAP"
expect_fail "engine unauthorized weft_engine_extra" "weft_engine_extra" \
    "$TMP_DIR/pos/libweft.so" "$TMP_DIR/engine_extra_global.so"

emit_symbols_c "$TMP_DIR/eng_my_global.c" "${ENGINE_SYMBOLS[@]}" my_exit
compile_so "$TMP_DIR/engine_my_global.so" "$TMP_DIR/eng_my_global.c"
expect_fail "engine global my_exit" "my_exit" \
    "$TMP_DIR/pos/libweft.so" "$TMP_DIR/engine_my_global.so"

# libweft missing export and extra unauthorized export.
emit_symbols_c "$TMP_DIR/weft_minus.c" \
    $(for s in "${WEFT_SYMBOLS[@]}"; do [ "$s" = weft_handle_signal ] || printf '%s ' "$s"; done)
compile_so "$TMP_DIR/libweft_missing.so" "$TMP_DIR/weft_minus.c" "$REPO_ROOT/weft.map"
expect_fail "libweft missing weft_handle_signal" \
    "missing expected export weft_handle_signal" \
    "$TMP_DIR/libweft_missing.so" "$TMP_DIR/pos/libweft-engine.so"

emit_symbols_c "$TMP_DIR/weft_extra.c" "${WEFT_SYMBOLS[@]}" weft_extra
compile_so "$TMP_DIR/libweft_extra.so" "$TMP_DIR/weft_extra.c"
expect_fail "libweft unauthorized weft_extra" "weft_extra" \
    "$TMP_DIR/libweft_extra.so" "$TMP_DIR/pos/libweft-engine.so"

# ---------------------------------------------------------------------------
# Fake nm to exercise LOCAL dynamic-symbol entries.
# ---------------------------------------------------------------------------
FAKE_BIN="$TMP_DIR/fakebin"
mkdir -p "$FAKE_BIN"
cat > "$FAKE_BIN/nm" <<EOF
#!/usr/bin/env bash
base="\$(basename "\${@: -1}")"
if [ "\$base" = "libweft.so" ] && [ -n "\${FAKE_NM_LIBWEFT:-}" ]; then
    cat "\$FAKE_NM_LIBWEFT"
    exit 0
fi
if [ "\$base" = "libweft-engine.so" ] && [ -n "\${FAKE_NM_ENGINE:-}" ]; then
    cat "\$FAKE_NM_ENGINE"
    exit 0
fi
exec "$REAL_NM" "\$@"
EOF
chmod +x "$FAKE_BIN/nm"

write_engine_listing() {
    local out="$1"
    shift
    : > "$out"
    local sym
    for sym in "${ENGINE_SYMBOLS[@]}"; do
        printf '%s T 1000 10\n' "$sym" >> "$out"
    done
    local line
    for line in "$@"; do
        printf '%s\n' "$line" >> "$out"
    done
}

write_engine_listing "$TMP_DIR/listing_allowed_glue.txt" \
    "calloc t 100 10" "dlopen t 200 10" "dlsym t 300 10" "free t 400 10"
expect_pass_fake_engine_nm "engine allowed LOCAL glue calloc/dlopen/dlsym/free" \
    "$TMP_DIR/pos/libweft.so" "$TMP_DIR/pos/libweft-engine.so" \
    "$TMP_DIR/listing_allowed_glue.txt" \
    'allowed LOCAL glue: calloc dlopen dlsym free'

write_engine_listing "$TMP_DIR/listing_my_exit.txt" \
    "calloc t 100 10" "dlopen t 200 10" "dlsym t 300 10" "free t 400 10" \
    "my_exit t 500 10"
expect_fail "engine LOCAL my_exit" "my_exit" \
    "$TMP_DIR/pos/libweft.so" "$TMP_DIR/pos/libweft-engine.so" \
    engine "$TMP_DIR/listing_my_exit.txt"

write_engine_listing "$TMP_DIR/listing_my32_exit.txt" \
    "my32_exit t 500 10"
expect_fail "engine LOCAL my32_exit" "my32_exit" \
    "$TMP_DIR/pos/libweft.so" "$TMP_DIR/pos/libweft-engine.so" \
    engine "$TMP_DIR/listing_my32_exit.txt"

write_engine_listing "$TMP_DIR/listing_extra_local.txt" "hidden_glue t 500 10"
expect_fail "engine unauthorized LOCAL hidden_glue" "unauthorized LOCAL symbol 'hidden_glue'" \
    "$TMP_DIR/pos/libweft.so" "$TMP_DIR/pos/libweft-engine.so" \
    engine "$TMP_DIR/listing_extra_local.txt"

# ---------------------------------------------------------------------------
# Forbidden DT_NEEDED dependencies (readelf -d + ldd).
# ---------------------------------------------------------------------------
DEPS_DIR="$TMP_DIR/deps"
mkdir -p "$DEPS_DIR"
printf 'int weft_stub_dep(void) { return 0; }\n' > "$TMP_DIR/stub_dep.c"
for dep in libbox64.so libbox64-shared.so libnbl.so libpython3.so; do
    cc -shared -fPIC -Wl,-soname,"$dep" "$TMP_DIR/stub_dep.c" -o "$DEPS_DIR/$dep"
    out="$TMP_DIR/engine_dep_${dep%.so}.so"
    cc -shared -fPIC -O2 "$TMP_DIR/engine_pos.c" \
        -Wl,--version-script="$ENGINE_MAP" \
        -L"$DEPS_DIR" -Wl,--no-as-needed -Wl,-rpath,"$DEPS_DIR" \
        -l:"$dep" -o "$out"
    readelf -d "$out" | grep -q "\[$dep\]" \
        || fail "fixture setup: fake engine missing DT_NEEDED $dep"
    expect_fail "engine forbidden dependency $dep" "$dep" \
        "$TMP_DIR/pos/libweft.so" "$out"
done

# Transitive ldd-only forbidden dependency: engine NEEDED is a clean helper
# library, but ldd resolves libpython3.so through that helper.
TRANS_DIR="$TMP_DIR/transitive"
mkdir -p "$TRANS_DIR"
cp "$DEPS_DIR/libpython3.so" "$TRANS_DIR/libpython3.so"
cc -shared -fPIC "$TMP_DIR/stub_dep.c" \
    -Wl,--no-as-needed -Wl,-soname,libweft_mid.so -Wl,-rpath,'$ORIGIN' \
    "$TRANS_DIR/libpython3.so" \
    -o "$TRANS_DIR/libweft_mid.so"
cc -shared -fPIC -O2 "$TMP_DIR/engine_pos.c" \
    -Wl,--version-script="$ENGINE_MAP" -Wl,-rpath,'$ORIGIN' \
    -Wl,--no-as-needed "$TRANS_DIR/libweft_mid.so" \
    -o "$TRANS_DIR/engine_transitive_dep.so"
if readelf -d "$TRANS_DIR/engine_transitive_dep.so" | grep -q 'libpython3'; then
    fail "fixture setup: transitive engine unexpectedly has direct libpython3 DT_NEEDED"
fi
ldd "$TRANS_DIR/engine_transitive_dep.so" | grep -q 'libpython3' \
    || fail "fixture setup: transitive engine ldd does not show libpython3"
expect_fail "engine ldd-only forbidden dependency libpython3.so" \
    "ldd engine_transitive_dep.so references forbidden library" \
    "$TMP_DIR/pos/libweft.so" "$TRANS_DIR/engine_transitive_dep.so"

echo "PASS: weft packaging verification self-test complete ($PASS_COUNT checks)"
exit 0
