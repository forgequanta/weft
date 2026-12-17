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
    echo "[FAIL] loader.setup: mktemp failed"
    exit 1
}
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
# Host runner syntax check (or full link when running).
# ---------------------------------------------------------------------------
if ! "$CC_BIN" -std=gnu11 -Wall -Wextra -O2 \
    -I"$INITIAL_DIR" -I"$REPO_ROOT/include" -I"$SCRIPT_DIR" \
    "${FEATURE_DEFS[@]}" -fsyntax-only "$SCRIPT_DIR/loader_runner.c"; then
    echo "[FAIL] loader.compile.host_runner: syntax check failed for loader_runner.c"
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
    -I"$INITIAL_DIR" -I"$REPO_ROOT/include" -I"$SCRIPT_DIR" \
    "${FEATURE_DEFS[@]}" "$SCRIPT_DIR/loader_runner.c" \
    -o "$RUNNER" \
    -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -lweft -pthread -ldl \
    >"$TMP_ROOT/host_link.log" 2>&1; then
    echo "[FAIL] loader.host_link: failed to link host runner against $BUILD_DIR/libweft.so (loader API not implemented?)"
    grep -o "undefined reference to .*" "$TMP_ROOT/host_link.log" 2>/dev/null \
        | sort -u | head -n 10 | sed 's/^/  /'
    exit 1
fi

export WEFT_LOADER_FIXTURE_DIR="$FIXTURES"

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
