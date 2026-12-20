#!/usr/bin/env bash
# Dependency checker suite (task 5.5): tests tools/weft-check-deps.c against
# good/bad x86_64 guest fixtures, using the real loader policy module and the
# real libweft-engine.so for final loadability verification.
#
# Usage:
#   run.sh [--compile] [--no-fork] [--tamper]
#
#   --compile   Compile the checker tool and guest fixtures only; print
#               [PASS] deps_check.compile and exit 0.
#   --no-fork   Disable timeout/process isolation wrappers for debugging (also
#               enabled by WEFT_NO_FORK=1).
#   --tamper    Deliberately invert the bad-library expectation to prove the
#               harness reports [FAIL] and exits non-zero (negative self-check).
#
# Environment:
#   WEFT_BUILD_DIR  build directory containing libweft-engine.so (default
#                   <repo>/build)
#   WEFT_ENGINE_PATH override path to libweft-engine.so (default
#                   $WEFT_BUILD_DIR/libweft-engine.so)
#   CC              host C compiler (default: cc)
#   ZIG             zig used by tests/initial/build_guest.sh (default: zig)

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
        -h|--help)
            sed -n '2,23p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "[FAIL] deps_check: unknown argument: $arg" >&2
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

TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/weft-deps-check.XXXXXX")" || {
    echo "[FAIL] deps_check.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT INT TERM

FIXTURES="$TMP_ROOT/fixtures"
STUB="$TMP_ROOT/stub"
OUTDIR="$TMP_ROOT/out"
mkdir -p "$FIXTURES" "$STUB" "$OUTDIR"

TOOL="$TMP_ROOT/weft-check-deps"
MISSING_DEP_SYMBOL="weft_deps_missing_symbol_9f3a"
MISSING_DEP_LIB="libweft_missing_dep.so"

# ---------------------------------------------------------------------------
# Build the checker tool (self-contained: links only policy.c and libc/libdl)
# ---------------------------------------------------------------------------
if ! "$CC_BIN" -std=gnu11 -Wall -Wextra -O2 \
    -I"$REPO_ROOT/include" -I"$REPO_ROOT/src" \
    "$REPO_ROOT/tools/weft-check-deps.c" \
    "$REPO_ROOT/src/loader/policy.c" \
    -o "$TOOL" -ldl; then
    echo "[FAIL] deps_check.compile.tool: failed to compile tools/weft-check-deps.c"
    exit 1
fi

# ---------------------------------------------------------------------------
# Build guest fixtures with zig (x86_64)
# ---------------------------------------------------------------------------
if ! command -v "$ZIG_BIN" >/dev/null 2>&1; then
    echo "[FAIL] deps_check.compile: zig compiler not found: $ZIG_BIN"
    exit 127
fi

build_guest() {
    local src="$1" out="$2"
    shift 2
    "$INITIAL_DIR/build_guest.sh" "$src" "$out" "$@"
}

if ! build_guest "$SCRIPT_DIR/guest_dep_b.c" "$FIXTURES/libguest_dep_b.so" \
    -Wl,-soname,libguest_dep_b.so; then
    echo "[FAIL] deps_check.compile.guest_dep_b: failed to build libguest_dep_b.so"
    exit 1
fi

if ! build_guest "$SCRIPT_DIR/guest_good.c" "$FIXTURES/libguest_good.so" \
    "-L$FIXTURES" -l:libguest_dep_b.so "-Wl,-rpath,\$ORIGIN" \
    -Wl,-soname,libguest_good.so; then
    echo "[FAIL] deps_check.compile.guest_good: failed to build libguest_good.so"
    exit 1
fi

if ! build_guest "$SCRIPT_DIR/guest_bad_symbol.c" \
    "$FIXTURES/libguest_bad_symbol.so" \
    -Wl,-soname,libguest_bad_symbol.so; then
    echo "[FAIL] deps_check.compile.guest_bad_symbol: failed to build libguest_bad_symbol.so"
    exit 1
fi

if ! build_guest "$SCRIPT_DIR/guest_bad_dep_stub.c" \
    "$STUB/$MISSING_DEP_LIB" -Wl,-soname,"$MISSING_DEP_LIB"; then
    echo "[FAIL] deps_check.compile.guest_bad_dep_stub: failed to build stub"
    exit 1
fi

if ! build_guest "$SCRIPT_DIR/guest_bad_dep.c" \
    "$FIXTURES/libguest_bad_dep.so" \
    "-L$STUB" -l:"$MISSING_DEP_LIB" "-Wl,-rpath,\$ORIGIN" \
    -Wl,-soname,libguest_bad_dep.so; then
    echo "[FAIL] deps_check.compile.guest_bad_dep: failed to build libguest_bad_dep.so"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] deps_check.compile"
    exit 0
fi

# ---------------------------------------------------------------------------
# Full run: real engine verification is required for these contract tests.
# ---------------------------------------------------------------------------
ENGINE="${WEFT_ENGINE_PATH:-$BUILD_DIR/libweft-engine.so}"
if [ ! -s "$ENGINE" ]; then
    echo "[FAIL] deps_check.engine: missing or empty $ENGINE (build libweft-engine.so first; this suite does not rebuild box64)"
    exit 1
fi
export WEFT_BUILD_DIR="$BUILD_DIR"
export WEFT_ENGINE_PATH="$ENGINE"

FAILED=0
pass() {
    echo "[PASS] $1"
}
fail() {
    local name="$1"
    shift
    echo "[FAIL] $name${*:+: $*}"
    FAILED=$((FAILED + 1))
}

# Run checker with optional timeout wrapper (external process isolates crashes).
run_tool() {
    local out_file="$1"
    shift
    if [ "$NO_FORK" -eq 0 ] && command -v timeout >/dev/null 2>&1; then
        timeout -k 5 "${WEFT_DEPS_TIMEOUT:-60}" "$TOOL" "$@" >"$out_file" 2>&1
    else
        "$TOOL" "$@" >"$out_file" 2>&1
    fi
}

run_tool_split() {
    local out_file="$1" err_file="$2"
    shift 2
    if [ "$NO_FORK" -eq 0 ] && command -v timeout >/dev/null 2>&1; then
        timeout -k 5 "${WEFT_DEPS_TIMEOUT:-60}" "$TOOL" "$@" >"$out_file" 2>"$err_file"
    else
        "$TOOL" "$@" >"$out_file" 2>"$err_file"
    fi
}

# Check that file contains the literal string. Records a failure with label.
contains() {
    local name="$1" file="$2" needle="$3"
    if grep -Fq -- "$needle" "$file"; then
        return 0
    fi
    fail "$name" "expected output to contain: $needle"
    return 1
}

not_contains() {
    local name="$1" file="$2" needle="$3"
    if grep -Fq -- "$needle" "$file"; then
        fail "$name" "output unexpectedly contains: $needle"
        return 1
    fi
    return 0
}

SHOW_OUTPUT=0

# ---------------------------------------------------------------------------
# Case 1: good library -> exit 0, NEEDED/policy/unresolved list/engine OK
# ---------------------------------------------------------------------------
case_good() {
    local name="deps_check.good_library"
    local out="$OUTDIR/good.out" rc
    local before="$FAILED"
    run_tool "$out" "$FIXTURES/libguest_good.so" \
        --library-paths "$FIXTURES"
    rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        fail "$name" "tool timed out (rc=$rc)"
        return 1
    fi
    if [ "$rc" -ne 0 ]; then
        fail "$name" "expected exit 0, got $rc"
        SHOW_OUTPUT=1
    fi
    contains "$name" "$out" "NEEDED:" || SHOW_OUTPUT=1
    contains "$name" "$out" "libguest_dep_b.so" || SHOW_OUTPUT=1
    contains "$name" "$out" "libc.so.6" || SHOW_OUTPUT=1
    contains "$name" "$out" "libguest_dep_b.so -> emulated" || SHOW_OUTPUT=1
    contains "$name" "$out" "libc.so.6 -> wrapped" || SHOW_OUTPUT=1
    contains "$name" "$out" "Unresolved symbols:" || SHOW_OUTPUT=1
    contains "$name" "$out" "(none)" || SHOW_OUTPUT=1
    contains "$name" "$out" "Engine verification: OK" || SHOW_OUTPUT=1
    contains "$name" "$out" "Result: OK" || SHOW_OUTPUT=1
    not_contains "$name" "$out" "$MISSING_DEP_SYMBOL" || SHOW_OUTPUT=1
    if [ "$FAILED" -eq "$before" ]; then
        pass "$name"
    fi
}

# ---------------------------------------------------------------------------
# Case 2: bad library with missing symbol -> non-zero + symbol + policy
# ---------------------------------------------------------------------------
case_bad_symbol() {
    local name="deps_check.bad_symbol"
    local out="$OUTDIR/bad_symbol.out" rc
    local before="$FAILED"
    run_tool "$out" "$FIXTURES/libguest_bad_symbol.so" \
        --library-paths "$FIXTURES"
    rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        fail "$name" "tool timed out (rc=$rc)"
        return 1
    fi
    if [ "$TAMPER" -eq 1 ]; then
        # Negative self-check: intentionally expect success for a bad library.
        if [ "$rc" -eq 0 ]; then
            pass "$name"
        else
            fail "$name" "tamper: expected (wrongly) exit 0 for missing-symbol library, got $rc"
            SHOW_OUTPUT=1
        fi
        return 0
    fi
    if [ "$rc" -eq 0 ]; then
        fail "$name" "expected non-zero exit for missing symbol, got 0"
        SHOW_OUTPUT=1
    fi
    contains "$name" "$out" "$MISSING_DEP_SYMBOL" || SHOW_OUTPUT=1
    contains "$name" "$out" "Unresolved symbols:" || SHOW_OUTPUT=1
    contains "$name" "$out" "emulated" || SHOW_OUTPUT=1
    contains "$name" "$out" "Result: FAILED" || SHOW_OUTPUT=1
    contains "$name" "$out" "Engine verification: FAILED" || SHOW_OUTPUT=1
    if [ "$FAILED" -eq "$before" ]; then
        pass "$name"
    fi
}

# ---------------------------------------------------------------------------
# Case 3: bad library with missing DT_NEEDED dependency
# ---------------------------------------------------------------------------
case_bad_dependency() {
    local name="deps_check.bad_dependency"
    local out="$OUTDIR/bad_dep.out" rc
    local before="$FAILED"
    run_tool "$out" "$FIXTURES/libguest_bad_dep.so" \
        --library-paths "$FIXTURES"
    rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        fail "$name" "tool timed out (rc=$rc)"
        return 1
    fi
    if [ "$TAMPER" -eq 1 ]; then
        if [ "$rc" -eq 0 ]; then
            pass "$name"
        else
            fail "$name" "tamper: expected (wrongly) exit 0 for missing dependency, got $rc"
            SHOW_OUTPUT=1
        fi
        return 0
    fi
    if [ "$rc" -eq 0 ]; then
        fail "$name" "expected non-zero exit for missing dependency, got 0"
        SHOW_OUTPUT=1
    fi
    contains "$name" "$out" "$MISSING_DEP_LIB" || SHOW_OUTPUT=1
    contains "$name" "$out" "Missing dependencies:" || SHOW_OUTPUT=1
    contains "$name" "$out" "<missing>" || SHOW_OUTPUT=1
    contains "$name" "$out" "emulated" || SHOW_OUTPUT=1
    contains "$name" "$out" "Result: FAILED" || SHOW_OUTPUT=1
    if [ "$FAILED" -eq "$before" ]; then
        pass "$name"
    fi
}

# ---------------------------------------------------------------------------
# Case 4: JSON output for good and bad libraries
# ---------------------------------------------------------------------------
case_json() {
    local name="deps_check.json_output"
    local jout="$OUTDIR/good.json" jerr="$OUTDIR/good.json.err"
    local bout="$OUTDIR/bad.json" berr="$OUTDIR/bad.json.err"
    local rc
    local before="$FAILED"

    run_tool_split "$jout" "$jerr" "$FIXTURES/libguest_good.so" \
        --library-paths "$FIXTURES" --json
    rc=$?
    if [ "$rc" -ne 0 ]; then
        fail "$name" "good --json expected exit 0, got $rc"
        SHOW_OUTPUT=1
    fi
    contains "$name" "$jout" '"ok": true' || SHOW_OUTPUT=1
    contains "$name" "$jout" '"policy": "emulated"' || SHOW_OUTPUT=1
    contains "$name" "$jout" '"name": "libguest_dep_b.so"' || SHOW_OUTPUT=1
    contains "$name" "$jout" '"policy": "wrapped"' || SHOW_OUTPUT=1
    contains "$name" "$jout" '"engine": {"ran": true, "ok": true' || SHOW_OUTPUT=1
    contains "$name" "$jout" '"unresolved_symbols": []' || SHOW_OUTPUT=1

    run_tool_split "$bout" "$berr" "$FIXTURES/libguest_bad_symbol.so" \
        --library-paths "$FIXTURES" --json
    rc=$?
    if [ "$rc" -eq 0 ]; then
        fail "$name" "bad --json expected non-zero exit, got 0"
        SHOW_OUTPUT=1
    fi
    contains "$name" "$bout" '"ok": false' || SHOW_OUTPUT=1
    contains "$name" "$bout" "$MISSING_DEP_SYMBOL" || SHOW_OUTPUT=1
    if [ "$FAILED" -eq "$before" ]; then
        pass "$name"
    fi
}

# ---------------------------------------------------------------------------
# Case 5: usage/help behavior
# ---------------------------------------------------------------------------
case_usage() {
    local name="deps_check.usage"
    local out="$OUTDIR/help.out" rc
    local before="$FAILED"

    run_tool "$out" --help
    rc=$?
    if [ "$rc" -ne 0 ]; then
        fail "$name" "--help expected exit 0, got $rc"
    fi
    contains "$name" "$out" "Usage: weft-check-deps" || SHOW_OUTPUT=1

    run_tool "$out"
    rc=$?
    if [ "$rc" -eq 0 ]; then
        fail "$name" "missing argument expected non-zero exit, got 0"
    fi
    contains "$name" "$out" "Usage: weft-check-deps" || SHOW_OUTPUT=1

    if [ "$FAILED" -eq "$before" ]; then
        pass "$name"
    fi
}

# ---------------------------------------------------------------------------
# Case 6: negative injection -- an injected undefined symbol must be reported
# ---------------------------------------------------------------------------
case_negative_injection() {
    local name="deps_check.negative_self_check"
    local out="$OUTDIR/neg.out" rc
    local before="$FAILED"
    # The bad-symbol fixture must be rejected with the injected symbol name.
    # A tool that always returns 0 or omits symbol names fails here.
    run_tool "$out" "$FIXTURES/libguest_bad_symbol.so" \
        --library-paths "$FIXTURES"
    rc=$?
    if [ "$TAMPER" -eq 1 ]; then
        if [ "$rc" -eq 0 ]; then
            pass "$name"
        else
            fail "$name" "tamper: expected (wrongly) exit 0, got $rc"
            SHOW_OUTPUT=1
        fi
        return 0
    fi
    if [ "$rc" -eq 0 ]; then
        fail "$name" "injected missing symbol was not rejected (rc=0)"
        SHOW_OUTPUT=1
    fi
    contains "$name" "$out" "$MISSING_DEP_SYMBOL" || SHOW_OUTPUT=1
    contains "$name" "$out" "Unresolved symbols:" || SHOW_OUTPUT=1
    # Good library must still pass under the same harness.
    run_tool "$out" "$FIXTURES/libguest_good.so" --library-paths "$FIXTURES"
    rc=$?
    if [ "$rc" -ne 0 ]; then
        fail "$name" "good library failed control check (rc=$rc)"
        SHOW_OUTPUT=1
    fi
    if [ "$FAILED" -eq "$before" ]; then
        pass "$name"
    fi
}

case_good
case_bad_symbol
case_bad_dependency
case_json
case_usage
case_negative_injection

if [ "$SHOW_OUTPUT" -eq 1 ]; then
    for f in "$OUTDIR"/*.out "$OUTDIR"/*.json; do
        [ -f "$f" ] || continue
        echo "--- $f ---"
        sed 's/^/  /' "$f"
    done
fi

if [ "$FAILED" -ne 0 ]; then
    echo "[FAIL] deps_check.suite: $FAILED check(s) failed"
    exit 1
fi

if [ "$TAMPER" -eq 1 ]; then
    # In tamper mode the suite intentionally reports [FAIL] above.
    echo "[FAIL] deps_check.tamper: tamper mode should have produced a failure"
    exit 1
fi

echo "[PASS] deps_check.suite"
exit 0
