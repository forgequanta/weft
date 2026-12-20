#!/usr/bin/env bash
# Loader initial suite (task 5.2): guest fixture build + loader contract tests.
#
# Usage:
#   run.sh [--compile] [--no-fork] [--tamper]
#
#   --compile   Build the x86_64 guest fixtures and syntax-check the host
#               runner only. Prints [PASS] loader.compile and exits 0. Optional
#               toolchain features that cannot be built (e.g. IFUNC, symbol
#               versioning, local-exec TLS in a DSO) are reported as [SKIP].
#   --no-fork   Run cases in the parent process for debugging (also enabled by
#               WEFT_NO_FORK=1).
#   --tamper    Negative self-check: inject a deliberate contract failure and
#               verify the suite reports [FAIL] and exits non-zero.
#
# Environment:
#   WEFT_BUILD_DIR  build directory containing libweft.so (default <repo>/build)
#   CC              host C compiler (default: cc)
#   ZIG             zig executable used for x86_64 guest fixtures (default: zig)

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
CC_BIN="${CC:-cc}"
ZIG_BIN="${ZIG:-zig}"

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
        *)
            echo "[FAIL] loader: unknown argument: $arg" >&2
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

TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/weft-loader.XXXXXX")" || {
    echo "[FAIL] loader.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
# Route runner-created event logs through TMP_ROOT so the EXIT/TERM trap
# removes them even when a case crashes or times out.
export TMPDIR="$TMP_ROOT"
cleanup() {
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT INT TERM

FIXTURES="$TMP_ROOT/fixtures"
PROBE="$TMP_ROOT/probe"
STUB="$TMP_ROOT/stub"
mkdir -p "$FIXTURES" "$PROBE" "$STUB"

zig_cc() {
    "$ZIG_BIN" cc -target x86_64-linux-gnu -shared -fPIC -O2 "$@"
}

if ! command -v "$ZIG_BIN" >/dev/null 2>&1; then
    echo "[FAIL] loader.compile: zig compiler not found: $ZIG_BIN"
    exit 127
fi

# ---------------------------------------------------------------------------
# Toolchain feature probes (so unsupported features become [SKIP], not a
# compile failure).
# ---------------------------------------------------------------------------
HAVE_IFUNC=0
cat > "$PROBE/ifunc.c" <<'EOF'
static int impl(void) { return 1; }
static void *resolver(void) { return (void *)impl; }
int probe_ifunc(void) __attribute__((ifunc("resolver")));
EOF
if zig_cc -o "$PROBE/ifunc.so" "$PROBE/ifunc.c" >/dev/null 2>&1; then
    HAVE_IFUNC=1
else
    echo "[SKIP] loader.compile.ifunc: toolchain cannot build GNU IFUNC guest fixture"
fi

HAVE_VER=0
cat > "$PROBE/ver.c" <<'EOF'
int probe_ver_impl(void) { return 1; }
__asm__(".symver probe_ver_impl, probe_ver@@WEFT_PROBE_1.0");
EOF
cat > "$PROBE/ver.map" <<'EOF'
WEFT_PROBE_1.0 { global: *; };
EOF
if zig_cc -Wl,--version-script="$PROBE/ver.map" -o "$PROBE/ver.so" "$PROBE/ver.c" >/dev/null 2>&1; then
    HAVE_VER=1
else
    echo "[SKIP] loader.compile.symbol_version: toolchain cannot build versioned symbol fixture"
fi

HAVE_TLS_LE=0
cat > "$PROBE/tls_le.c" <<'EOF'
__thread int probe_le __attribute__((tls_model("local-exec"))) = 1;
int probe_get_le(void) { return probe_le; }
EOF
if zig_cc -o "$PROBE/tls_le.so" "$PROBE/tls_le.c" >/dev/null 2>&1; then
    HAVE_TLS_LE=1
else
    echo "[SKIP] loader.compile.tls_local_exec: local-exec TLS in a shared object is rejected by toolchain/linker (R_X86_64_TPOFF32)"
fi

HAVE_VER_MISSING_FIXTURE=0
FEATURE_DEFS=(
    "-DWEFT_HAVE_IFUNC=$HAVE_IFUNC"
    "-DWEFT_HAVE_SYMBOL_VERSION=$HAVE_VER"
    "-DWEFT_HAVE_TLS_LE=$HAVE_TLS_LE"
    "-DWEFT_HAVE_VERSION_MISSING_FIXTURE=$HAVE_VER_MISSING_FIXTURE"
)

# ---------------------------------------------------------------------------
# Guest fixture libraries.
# ---------------------------------------------------------------------------
B_ARGS=(
    "-DWEFT_HAVE_IFUNC=$HAVE_IFUNC"
    "-DWEFT_HAVE_SYMBOL_VERSION=$HAVE_VER"
    "-Wl,-soname,libguest_dep_b.so"
)
if [ "$HAVE_VER" -eq 1 ]; then
    B_ARGS+=("-Wl,--version-script=$SCRIPT_DIR/guest_dep_b.map")
fi

if ! "$INITIAL_DIR/build_guest.sh" "$INITIAL_DIR/guest_dep_b.c" \
    "$FIXTURES/libguest_dep_b.so" "${B_ARGS[@]}"; then
    echo "[FAIL] loader.compile.guest_dep_b: failed to build libguest_dep_b.so"
    exit 1
fi

DEP_COMMON_ARGS=(
    "-DWEFT_HAVE_IFUNC=$HAVE_IFUNC"
    "-DWEFT_HAVE_SYMBOL_VERSION=$HAVE_VER"
    "-DWEFT_HAVE_TLS_LE=$HAVE_TLS_LE"
    "-L$FIXTURES"
    "-l:libguest_dep_b.so"
    "-Wl,-rpath,\$ORIGIN"
    "$SCRIPT_DIR/guest_dso_handle.c"
)

if ! "$INITIAL_DIR/build_guest.sh" "$INITIAL_DIR/guest_dep.c" \
    "$FIXTURES/libguest_dep.so" "${DEP_COMMON_ARGS[@]}" \
    "-Wl,--disable-new-dtags" "-Wl,-soname,libguest_dep.so"; then
    echo "[FAIL] loader.compile.guest_dep: failed to build libguest_dep.so"
    exit 1
fi

if ! "$INITIAL_DIR/build_guest.sh" "$INITIAL_DIR/guest_dep.c" \
    "$FIXTURES/libguest_dep_runpath.so" "${DEP_COMMON_ARGS[@]}" \
    "-Wl,--enable-new-dtags" "-Wl,-soname,libguest_dep_runpath.so"; then
    echo "[FAIL] loader.compile.guest_dep_runpath: failed to build libguest_dep_runpath.so"
    exit 1
fi

# A guest library linked against a stub providing WEFT_2.0; at runtime the
# real libguest_dep_b.so only provides WEFT_1.0 so loading must fail.
if [ "$HAVE_VER" -eq 1 ]; then
    cat > "$PROBE/stub_ver.c" <<'EOF'
int dep_b_versioned_impl(void) { return 5; }
__asm__(".symver dep_b_versioned_impl, dep_b_versioned@@WEFT_2.0");
EOF
    cat > "$PROBE/stub_ver.map" <<'EOF'
WEFT_2.0 { global: *; };
EOF
    if zig_cc -Wl,-soname,libguest_dep_b.so \
        -Wl,--version-script="$PROBE/stub_ver.map" \
        -o "$STUB/libguest_dep_b.so" "$PROBE/stub_ver.c"; then
        if "$INITIAL_DIR/build_guest.sh" \
            "$SCRIPT_DIR/guest_ver_missing.c" \
            "$FIXTURES/libguest_ver_missing.so" \
            "-L$STUB" "-l:libguest_dep_b.so" "-Wl,-rpath,\$ORIGIN"; then
            HAVE_VER_MISSING_FIXTURE=1
        else
            echo "[SKIP] loader.compile.symbol_version_missing: failed to build missing-version fixture"
        fi
    else
        echo "[SKIP] loader.compile.symbol_version_missing: failed to build versioned stub"
    fi
fi
# Rebuild FEATURE_DEFS now that fixture availability is known.
FEATURE_DEFS=(
    "-DWEFT_HAVE_IFUNC=$HAVE_IFUNC"
    "-DWEFT_HAVE_SYMBOL_VERSION=$HAVE_VER"
    "-DWEFT_HAVE_TLS_LE=$HAVE_TLS_LE"
    "-DWEFT_HAVE_VERSION_MISSING_FIXTURE=$HAVE_VER_MISSING_FIXTURE"
)

# ---------------------------------------------------------------------------
# Loader policy / search-isolation fixtures (task 5.1).
#
# $POLICY_DIR/<sub>/:
#   explicit/           parent needing libffi.so.6 (only in host defaults)
#   evil/               hostile env dir with marker-returning dependency
#   origin/             parent + co-located dependency found via $ORIGIN
#   explicit_evil_only/ parent whose dependency exists only in evil/
#   fake_libc/          fake x86 libc.so.6 with unique probe
#   fake_runtime/       fake x86 libstdc++.so.6 / libgcc_s.so.1 probes
#   stub/               build-time link stubs (never on runtime search path)
# ---------------------------------------------------------------------------
POLICY_DIR="$FIXTURES/policy"
mkdir -p "$POLICY_DIR/explicit" "$POLICY_DIR/evil" "$POLICY_DIR/origin" \
    "$POLICY_DIR/explicit_evil_only" "$POLICY_DIR/fake_libc" \
    "$POLICY_DIR/fake_runtime" "$POLICY_DIR/stub" "$POLICY_DIR/category"

cat > "$PROBE/policy_ffi_stub.c" <<'EOF'
char ffi_type_complex_double[8];
EOF
if ! zig_cc -Wl,-soname,libffi.so.6 -o "$POLICY_DIR/stub/libffi.so.6" \
    "$PROBE/policy_ffi_stub.c"; then
    echo "[FAIL] loader.compile.policy.ffi_stub: failed to build link stub"
    exit 1
fi
if ! zig_cc -Wl,-soname,libffi.so.6 -o "$POLICY_DIR/evil/libffi.so.6" \
    "$PROBE/policy_ffi_stub.c"; then
    echo "[FAIL] loader.compile.policy.evil_ffi: failed to build hostile-env stub"
    exit 1
fi

if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_isolation_parent.c" \
    "$POLICY_DIR/explicit/libpolicy_isolation_parent.so" \
    -L"$POLICY_DIR/stub" -Wl,--no-as-needed -l:libffi.so.6 -Wl,--as-needed \
    -Wl,-z,now -Wl,-soname,libpolicy_isolation_parent.so; then
    echo "[FAIL] loader.compile.policy.isolation_parent: failed to build fixture"
    exit 1
fi

if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_origin_dep.c" \
    "$POLICY_DIR/origin/libpolicy_origin_dep.so" \
    -Wl,-soname,libpolicy_origin_dep.so; then
    echo "[FAIL] loader.compile.policy.origin_dep: failed to build fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_origin_dep.c" \
    "$POLICY_DIR/evil/libpolicy_origin_dep.so" \
    -DWEFT_POLICY_EVIL=1 -Wl,-soname,libpolicy_origin_dep.so; then
    echo "[FAIL] loader.compile.policy.evil_dep: failed to build fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_origin_parent.c" \
    "$POLICY_DIR/origin/libpolicy_origin_parent.so" \
    -L"$POLICY_DIR/origin" -Wl,--no-as-needed -l:libpolicy_origin_dep.so \
    -Wl,--as-needed -Wl,-rpath,\$ORIGIN \
    -Wl,-soname,libpolicy_origin_parent.so; then
    echo "[FAIL] loader.compile.policy.origin_parent: failed to build fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_origin_parent.c" \
    "$POLICY_DIR/explicit_evil_only/libpolicy_evil_only_parent.so" \
    -L"$POLICY_DIR/origin" -Wl,--no-as-needed -l:libpolicy_origin_dep.so \
    -Wl,--as-needed -Wl,-soname,libpolicy_evil_only_parent.so; then
    echo "[FAIL] loader.compile.policy.evil_only_parent: failed to build fixture"
    exit 1
fi

if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_fake_libc.c" \
    "$POLICY_DIR/fake_libc/libc.so.6" \
    -Wl,-soname,libc.so.6; then
    echo "[FAIL] loader.compile.policy.fake_libc: failed to build fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_fake_libc.c" \
    "$POLICY_DIR/fake_libc/libcrypt.so.1" \
    -Wl,-soname,libcrypt.so.1; then
    echo "[FAIL] loader.compile.policy.fake_libcrypt: failed to build fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_fake_libc.c" \
    "$POLICY_DIR/fake_libc/libatomic.so.1" \
    -Wl,-soname,libatomic.so.1; then
    echo "[FAIL] loader.compile.policy.fake_libatomic: failed to build fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_fake_runtime.c" \
    "$POLICY_DIR/fake_runtime/libstdc++.so.6" \
    -Wl,-soname,libstdc++.so.6; then
    echo "[FAIL] loader.compile.policy.fake_libstdcxx: failed to build fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_policy_fake_runtime.c" \
    "$POLICY_DIR/fake_runtime/libgcc_s.so.1" \
    -DWEFT_POLICY_RUNTIME_GCC=1 -Wl,-soname,libgcc_s.so.1; then
    echo "[FAIL] loader.compile.policy.fake_libgcc: failed to build fixture"
    exit 1
fi

# Name-boundary fixtures for direct-engine-vs-policy classification checks:
# strict ".so(\.digits)*" matching rejects malformed suffixes and bare names.
for cat_name in libc.so.6.bad libc.so.6x libc.so libX11.so.6 \
    libX11-xcb.so.1 libXtst.so.6 libXt.so.6 libxcb-shape.so.0 \
    libpulse-mainloop-glib.so.0 libGL.so.1 libcrypt.so.1; do
    if ! "$INITIAL_DIR/build_guest.sh" \
        "$SCRIPT_DIR/guest_policy_fake_libc.c" \
        "$POLICY_DIR/category/$cat_name" \
        -Wl,-soname,"$cat_name"; then
        echo "[FAIL] loader.compile.policy.category.$cat_name: failed to build fixture"
        exit 1
    fi
done

# ---------------------------------------------------------------------------
# Task 5.4 IFUNC / ELF metadata red-test fixtures.
# ---------------------------------------------------------------------------
IFUNC_DIR="$FIXTURES/ifunc"
IFUNC_DEFAULT_DIR="$FIXTURES/ifunc_default"
IFUNC_CHAIN_DIR="$FIXTURES/ifunc_chain"
mkdir -p "$IFUNC_DIR" "$IFUNC_DEFAULT_DIR/lib" "$IFUNC_DEFAULT_DIR/lib64" \
    "$IFUNC_CHAIN_DIR"

if [ "$HAVE_IFUNC" -eq 1 ]; then
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_dep.c" \
        "$IFUNC_DIR/libguest_ifunc_dep.so" \
        -Wl,-z,now -Wl,-soname,libguest_ifunc_dep.so; then
        echo "[FAIL] loader.compile.ifunc_dep: failed to build libguest_ifunc_dep.so"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_parent.c" \
        "$IFUNC_DIR/libguest_ifunc_parent.so" \
        -L"$IFUNC_DIR" -Wl,--no-as-needed -l:libguest_ifunc_dep.so \
        -Wl,--as-needed -Wl,-soname,libguest_ifunc_parent.so; then
        echo "[FAIL] loader.compile.ifunc_parent: failed to build libguest_ifunc_parent.so"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_parent.c" \
        "$IFUNC_DIR/libguest_ifunc_parent_now.so" \
        -L"$IFUNC_DIR" -Wl,--no-as-needed -l:libguest_ifunc_dep.so \
        -Wl,--as-needed -Wl,-z,now -Wl,-soname,libguest_ifunc_parent_now.so; then
        echo "[FAIL] loader.compile.ifunc_parent_now: failed to build libguest_ifunc_parent_now.so"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_dep2.c" \
        "$IFUNC_DEFAULT_DIR/lib64/libguest_ifunc_dep2.so" \
        -Wl,-z,now -Wl,-soname,libguest_ifunc_dep2.so; then
        echo "[FAIL] loader.compile.ifunc_dep2: failed to build libguest_ifunc_dep2.so"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_parent2.c" \
        "$IFUNC_DEFAULT_DIR/lib/libguest_ifunc_parent2.so" \
        -L"$IFUNC_DEFAULT_DIR/lib64" -Wl,--no-as-needed \
        -l:libguest_ifunc_dep2.so -Wl,--as-needed \
        -Wl,-soname,libguest_ifunc_parent2.so; then
        echo "[FAIL] loader.compile.ifunc_parent2: failed to build libguest_ifunc_parent2.so"
        exit 1
    fi
    if ! zig_cc -c "$SCRIPT_DIR/guest_ifunc_shared_slot.S" \
        -DWEFT_SLOT_SYM=shared_slot_a \
        -o "$IFUNC_DIR/shared_slot_a.o"; then
        echo "[FAIL] loader.compile.ifunc_shared_slot_a: failed to compile slot asm"
        exit 1
    fi
    if ! zig_cc -c "$SCRIPT_DIR/guest_ifunc_shared_slot.S" \
        -DWEFT_SLOT_SYM=shared_slot_b \
        -o "$IFUNC_DIR/shared_slot_b.o"; then
        echo "[FAIL] loader.compile.ifunc_shared_slot_b: failed to compile slot asm"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_same_a.c" \
        "$IFUNC_DIR/libguest_ifunc_same_a.so" "$IFUNC_DIR/shared_slot_a.o" \
        -Wl,--version-script="$SCRIPT_DIR/guest_ifunc_same_a.map" \
        -Wl,-soname,libguest_ifunc_same_a.so; then
        echo "[FAIL] loader.compile.ifunc_same_a: failed to build same_a"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_same_b.c" \
        "$IFUNC_DIR/libguest_ifunc_same_b.so" "$IFUNC_DIR/shared_slot_b.o" \
        -Wl,--version-script="$SCRIPT_DIR/guest_ifunc_same_b.map" \
        -Wl,-soname,libguest_ifunc_same_b.so; then
        echo "[FAIL] loader.compile.ifunc_same_b: failed to build same_b"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_same_parent.c" \
        "$IFUNC_DIR/libguest_ifunc_same_parent.so" \
        -L"$IFUNC_DIR" -Wl,--no-as-needed \
        -l:libguest_ifunc_same_a.so -l:libguest_ifunc_same_b.so \
        -Wl,--as-needed -Wl,-rpath,\$ORIGIN \
        -Wl,-soname,libguest_ifunc_same_parent.so; then
        echo "[FAIL] loader.compile.ifunc_same_parent: failed to build same parent"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_many.c" \
        "$IFUNC_DIR/libguest_ifunc_many.so" \
        -Wl,-z,now -Wl,-soname,libguest_ifunc_many.so; then
        echo "[FAIL] loader.compile.ifunc_many: failed to build many fixture"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_many_parent.c" \
        "$IFUNC_DIR/libguest_ifunc_many_parent.so" \
        -L"$IFUNC_DIR" -Wl,--no-as-needed -l:libguest_ifunc_many.so \
        -Wl,--as-needed -Wl,-rpath,\$ORIGIN \
        -Wl,-soname,libguest_ifunc_many_parent.so; then
        echo "[FAIL] loader.compile.ifunc_many_parent: failed to build many parent"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_chain.c" \
        "$IFUNC_CHAIN_DIR/libifunc_chain_33.so" \
        -DWEFT_CHAIN_LEAF=1 -DWEFT_CHAIN_INDEX=33 \
        -Wl,-z,now -Wl,-soname,libifunc_chain_33.so; then
        echo "[FAIL] loader.compile.ifunc_chain_33: failed to build chain leaf"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_chain.c" \
        "$IFUNC_CHAIN_DIR/libifunc_chain_32.so" \
        -DWEFT_CHAIN_CALL_IFUNC=1 -DWEFT_CHAIN_INDEX=32 \
        -L"$IFUNC_CHAIN_DIR" -Wl,--no-as-needed \
        -l:libifunc_chain_33.so -Wl,--as-needed \
        -Wl,-rpath,\$ORIGIN -Wl,-soname,libifunc_chain_32.so; then
        echo "[FAIL] loader.compile.ifunc_chain_32: failed to build chain lib"
        exit 1
    fi
    for i in $(seq 31 -1 0); do
        next=$((i + 1))
        if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_chain.c" \
            "$IFUNC_CHAIN_DIR/libifunc_chain_$i.so" \
            -DWEFT_CHAIN_INDEX="$i" -DWEFT_CHAIN_NEXT="$next" \
            -L"$IFUNC_CHAIN_DIR" -Wl,--no-as-needed \
            -l:"libifunc_chain_$next.so" -Wl,--as-needed \
            -Wl,-rpath,\$ORIGIN -Wl,-soname,"libifunc_chain_$i.so"; then
            echo "[FAIL] loader.compile.ifunc_chain_$i: failed to build chain lib"
            exit 1
        fi
    done
    if ! zig_cc -c "$SCRIPT_DIR/guest_ifunc_cross_slot.S" \
        -o "$IFUNC_DIR/cross_slot.o"; then
        echo "[FAIL] loader.compile.ifunc_cross_slot: failed to compile slot asm"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_cross.c" \
        "$IFUNC_DIR/libguest_ifunc_cross.so" "$IFUNC_DIR/cross_slot.o" \
        -Wl,-z,now -Wl,-soname,libguest_ifunc_cross.so; then
        echo "[FAIL] loader.compile.ifunc_cross: failed to build cross-page fixture"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_ss_parent.c" \
        "$IFUNC_DIR/libguest_ifunc_ss_parent.so" \
        -L"$IFUNC_DIR" -Wl,--no-as-needed -l:libguest_ifunc_dep.so \
        -Wl,--as-needed -Wl,-rpath,\$ORIGIN \
        -Wl,-soname,libguest_ifunc_ss_parent.so; then
        echo "[FAIL] loader.compile.ifunc_ss_parent: failed to build sstrip parent"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_reentry.c" \
        "$IFUNC_DIR/libguest_ifunc_reentry.so" \
        -Wl,-z,now -Wl,-soname,libguest_ifunc_reentry.so; then
        echo "[FAIL] loader.compile.ifunc_reentry: failed to build reentry fixture"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_ifunc_irelative.c" \
        "$IFUNC_DIR/libguest_ifunc_irelative.so" \
        "$SCRIPT_DIR/guest_ifunc_irel_slot.S" \
        -Wl,-z,now -Wl,-soname,libguest_ifunc_irelative.so; then
        echo "[FAIL] loader.compile.ifunc_irelative: failed to build IRELATIVE fixture"
        exit 1
    fi
fi

# ---------------------------------------------------------------------------
# r8 path-alias / rollback / wrapped resource fixtures.
# ---------------------------------------------------------------------------
if [ "$HAVE_IFUNC" -eq 1 ]; then
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_alias_ifunc.c" \
        "$FIXTURES/libguest_alias.so" \
        -Wl,-soname,libguest_alias.so; then
        echo "[FAIL] loader.compile.guest_alias: failed to build alias fixture"
        exit 1
    fi
    mkdir -p "$FIXTURES/dupA" "$FIXTURES/dupB" \
        "$FIXTURES/dupB_other_soname"
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_alias_ifunc.c" \
        "$FIXTURES/dupA/libguest_alias.so" \
        -Wl,-soname,libguest_alias.so ||
       ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_alias_ifunc.c" \
        "$FIXTURES/dupB/libguest_alias.so" \
        -Wl,-soname,libguest_alias.so ||
       ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_alias_ifunc.c" \
        "$FIXTURES/dupA/other_alias.so" \
        -Wl,-soname,libguest_alias.so ||
       ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_alias_ifunc.c" \
        "$FIXTURES/dupB_other_soname/libguest_alias.so" \
        -Wl,-soname,libguest_alias_other.so; then
        echo "[FAIL] loader.compile.guest_alias_dups: failed to build duplicate alias fixtures"
        exit 1
    fi
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_rollback_ifunc.c" \
        "$FIXTURES/libguest_rollback_ifunc.so" \
        -L"$FIXTURES" -Wl,--no-as-needed -l:libguest_dep_b.so \
        -Wl,--as-needed -Wl,-rpath,\$ORIGIN \
        -Wl,-z,now -Wl,-soname,libguest_rollback_ifunc.so; then
        echo "[FAIL] loader.compile.guest_rollback: failed to build rollback fixture"
        exit 1
    fi
fi
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_wrapped_libc.c" \
    "$FIXTURES/libguest_wrapped_libc.so" \
    -Wl,-soname,libguest_wrapped_libc.so; then
    echo "[FAIL] loader.compile.guest_wrapped_libc: failed to build wrapped libc fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_realloc_fini.c" \
    "$FIXTURES/libguest_realloc_a.so" \
    -Wl,-soname,libguest_realloc_a.so; then
    echo "[FAIL] loader.compile.guest_realloc_a: failed to build realloc fini fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_realloc_b.c" \
    "$FIXTURES/libguest_realloc_b.so" \
    -Wl,-soname,libguest_realloc_b.so; then
    echo "[FAIL] loader.compile.guest_realloc_b: failed to build realloc B fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_cross_call_a.c" \
    "$FIXTURES/libguest_cross_a.so" \
    -Wl,-soname,libguest_cross_a.so; then
    echo "[FAIL] loader.compile.guest_cross_a: failed to build cross A fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_cross_call_b.c" \
    "$FIXTURES/libguest_cross_b.so" \
    -Wl,-soname,libguest_cross_b.so; then
    echo "[FAIL] loader.compile.guest_cross_b: failed to build cross B fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_trigger_open.c" \
    "$FIXTURES/libguest_trigger_open.so" \
    -Wl,-soname,libguest_trigger_open.so; then
    echo "[FAIL] loader.compile.guest_trigger_open: failed to build trigger fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_escape_a.c" \
    "$FIXTURES/libguest_escape_a.so" \
    -Wl,-soname,libguest_escape_a.so; then
    echo "[FAIL] loader.compile.guest_escape_a: failed to build escape A fixture"
    exit 1
fi
if [ "$HAVE_IFUNC" -eq 1 ]; then
    if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_escape_b.c" \
        "$FIXTURES/libguest_escape_b.so" \
        -Wl,-soname,libguest_escape_b.so; then
        echo "[FAIL] loader.compile.guest_escape_b: failed to build escape B fixture"
        exit 1
    fi
fi

# Task 5.5 dl_elf graph limit fixtures: template shared library with nine
# same-length DT_NEEDED placeholders that the runner patches into synthetic
# depth/visited graph trees under TMPDIR.
# ---------------------------------------------------------------------------
GRAPH_DIR="$FIXTURES/graph"
GRAPH_STUB_DIR="$PROBE/graph_stub"
mkdir -p "$GRAPH_DIR" "$GRAPH_STUB_DIR"
for k in $(seq 0 8); do
    stub_name="$(printf 'libgf_%07d.so' "$k")"
    if ! zig_cc -Wl,-soname,"$stub_name" \
        -o "$GRAPH_STUB_DIR/$stub_name" "$SCRIPT_DIR/guest_graph_chain.c"; then
        echo "[FAIL] loader.compile.graph_stub_$k: failed to build stub"
        exit 1
    fi
done
graph_link_args=()
for k in $(seq 0 8); do
    stub_name="$(printf 'libgf_%07d.so' "$k")"
    graph_link_args+=("-l:$stub_name")
done
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_graph_chain.c" \
    "$GRAPH_DIR/libgf_chain_template.so" \
    -L"$GRAPH_STUB_DIR" -Wl,--no-as-needed "${graph_link_args[@]}" \
    -Wl,--as-needed -Wl,-rpath,\$ORIGIN -Wl,-soname,libgf_0000000.so; then
    echo "[FAIL] loader.compile.graph_template: failed to build graph template"
    exit 1
fi

# ---------------------------------------------------------------------------
# Task 5.4 atfork unload/retention fixtures.
# ---------------------------------------------------------------------------
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_atfork.c" \
    "$FIXTURES/libguest_atfork.so" \
    -Wl,-soname,libguest_atfork.so; then
    echo "[FAIL] loader.compile.atfork: failed to build atfork fixture"
    exit 1
fi
if ! "$INITIAL_DIR/build_guest.sh" "$SCRIPT_DIR/guest_fork_driver.c" \
    "$FIXTURES/libguest_fork_driver.so" \
    -Wl,-soname,libguest_fork_driver.so; then
    echo "[FAIL] loader.compile.fork_driver: failed to build fork driver"
    exit 1
fi

# ---------------------------------------------------------------------------
# Host runner syntax check (or full link when running).
# policy.c is compiled into the runner as a test oracle for the documented
# loader policy decision (same precedent as tools/weft-check-deps.c).
# ---------------------------------------------------------------------------
if ! "$CC_BIN" -std=gnu11 -Wall -Wextra -O2 \
    -I"$INITIAL_DIR" -I"$REPO_ROOT/include" -I"$REPO_ROOT/src" -I"$SCRIPT_DIR" \
    "${FEATURE_DEFS[@]}" -fsyntax-only "$SCRIPT_DIR/loader_runner.c"; then
    echo "[FAIL] loader.compile.host_runner: syntax check failed for loader_runner.c"
    exit 1
fi
if ! "$CC_BIN" -std=gnu11 -Wall -Wextra -O2 \
    -I"$REPO_ROOT/include" -I"$REPO_ROOT/src" \
    -fsyntax-only "$REPO_ROOT/src/loader/policy.c"; then
    echo "[FAIL] loader.compile.policy_oracle: syntax check failed for policy.c"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] loader.compile"
    exit 0
fi

if [ ! -f "$BUILD_DIR/libweft.so" ]; then
    echo "[FAIL] loader.host_link: missing $BUILD_DIR/libweft.so"
    exit 1
fi

RUNNER="$TMP_ROOT/loader_runner"
if ! "$CC_BIN" -std=gnu11 -Wall -Wextra -O2 \
    -I"$INITIAL_DIR" -I"$REPO_ROOT/include" -I"$REPO_ROOT/src" -I"$SCRIPT_DIR" \
    "${FEATURE_DEFS[@]}" "$SCRIPT_DIR/loader_runner.c" \
    "$REPO_ROOT/src/loader/policy.c" \
    "$REPO_ROOT/src/loader/dl_elf.c" \
    -o "$RUNNER" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -lweft -pthread -ldl \
    >"$TMP_ROOT/host_link.log" 2>&1; then
    echo "[FAIL] loader.host_link: failed to link host runner against $BUILD_DIR/libweft.so (loader API not implemented?)"
    grep -o "undefined reference to .*" "$TMP_ROOT/host_link.log" 2>/dev/null \
        | sort -u | head -n 10 | sed 's/^/  /'
    exit 1
fi

export WEFT_LOADER_FIXTURE_DIR="$FIXTURES"
export WEFT_ENGINE_LIB="$BUILD_DIR/libweft-engine.so"

LOADER_TIMEOUT="${WEFT_LOADER_SUITE_TIMEOUT:-120}"
RUNNER_ARGS=()
if [ "$NO_FORK" -eq 1 ]; then
    RUNNER_ARGS+=(--no-fork)
fi
if [ "$TAMPER" -eq 1 ]; then
    RUNNER_ARGS+=(--tamper)
fi
if command -v timeout >/dev/null 2>&1; then
    timeout -k 5 "$LOADER_TIMEOUT" "$RUNNER" "${RUNNER_ARGS[@]}"
else
    "$RUNNER" "${RUNNER_ARGS[@]}"
fi
rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] loader.timeout: suite runner timed out after ${LOADER_TIMEOUT}s"
fi
exit "$rc"
