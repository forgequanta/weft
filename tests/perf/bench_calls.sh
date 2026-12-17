#!/usr/bin/env bash
# Weft performance, stability, and dynarec comparison benchmark (task 7.3).
#
# Usage:
#   tests/perf/bench_calls.sh [options]
#
# Options:
#   --compile              Build guest/host fixtures only; do not run.
#   --no-fork              Run benchmark cases in-process (debugging).
#   --repeat N             Stability load/dlopen/call/unload cycles (default 100).
#   --calls N              Guest calls per latency trial (default 20000).
#   --trials N             Measurement trials per metric (default 5).
#   --out DIR              Output directory for logs/table (default <build>/perf).
#   --real-engine          Enable real browser engine benchmark (default: auto if
#                          the real library exists).
#   --no-real-engine       Skip the optional real engine benchmark.
#   --skip-suites          Skip initial suite stability runs.
#   --suites-repeat N      Repeat key initial suites N times (default 3).
#   --real-calls N         Real get_param+free pairs per trial (default 200).
#   --dynarec 0|1          Restrict benchmark to one dynarec mode (default both).
#   --timeout SEC          Per-benchmark timeout seconds (default 180).
#   --tamper               Negative self-check: tamper expected add() result so
#                          the run must emit [FAIL] and exit non-zero.
#   --self-check           Verify --tamper fails as expected, then exit 0.
#   -h, --help             Show this help.
#
# Environment:
#   WEFT_BUILD_DIR    Build dir with libweft.so/libweft-engine.so (default <repo>/build)
#   REAL_ENGINE_LIB   Real engine path (default /opt/baidunetdisk/libbrowserengine-x86_64.so)
#   CC                Host C compiler (default cc)
#
# Notes:
# - Uses the existing build/libweft.so and build/libweft-engine.so; never
#   rebuilds box64 and never reads host BOX64_* variables for engine behavior.
#   dynarec is selected only through weft_config.dynarec = 0 or 1.
# - The equivalent fallback for problems under dynarec is weft_config.dynarec=0
#   (see docs/perf.md).
# - Real engine runs use a temporary isolated HOME and clean only their own
#   direct child processes; /opt/baidunetdisk and user HOME are never modified.

set -u

LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
CC_BIN="${CC:-cc}"
REAL_LIB="${REAL_ENGINE_LIB:-/opt/baidunetdisk/libbrowserengine-x86_64.so}"

COMPILE_ONLY=0
NO_FORK=0
REPEAT=100
CALLS=20000
TRIALS=5
OUT_DIR=""
REAL_MODE="auto"
SKIP_SUITES=0
SUITES_REPEAT=3
REAL_CALLS=200
DYNAREC_FILTER=""
CMD_TIMEOUT=180
TAMPER=0
SELF_CHECK=0

usage() {
    sed -n '2,37p' "$0" | sed 's/^# \{0,1\}//'
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --compile)
            COMPILE_ONLY=1
            ;;
        --no-fork)
            NO_FORK=1
            ;;
        --repeat)
            REPEAT="${2:-}"
            shift
            ;;
        --repeat=*)
            REPEAT="${1#--repeat=}"
            ;;
        --calls)
            CALLS="${2:-}"
            shift
            ;;
        --calls=*)
            CALLS="${1#--calls=}"
            ;;
        --trials)
            TRIALS="${2:-}"
            shift
            ;;
        --trials=*)
            TRIALS="${1#--trials=}"
            ;;
        --out)
            OUT_DIR="${2:-}"
            shift
            ;;
        --out=*)
            OUT_DIR="${1#--out=}"
            ;;
        --real-engine)
            REAL_MODE="on"
            ;;
        --no-real-engine)
            REAL_MODE="off"
            ;;
        --skip-suites)
            SKIP_SUITES=1
            ;;
        --suites-repeat)
            SUITES_REPEAT="${2:-}"
            shift
            ;;
        --suites-repeat=*)
            SUITES_REPEAT="${1#--suites-repeat=}"
            ;;
        --real-calls)
            REAL_CALLS="${2:-}"
            shift
            ;;
        --real-calls=*)
            REAL_CALLS="${1#--real-calls=}"
            ;;
        --dynarec)
            DYNAREC_FILTER="${2:-}"
            shift
            ;;
        --dynarec=*)
            DYNAREC_FILTER="${1#--dynarec=}"
            ;;
        --timeout)
            CMD_TIMEOUT="${2:-}"
            shift
            ;;
        --timeout=*)
            CMD_TIMEOUT="${1#--timeout=}"
            ;;
        --tamper)
            TAMPER=1
            ;;
        --self-check)
            SELF_CHECK=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[FAIL] perf: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

for v in REPEAT CALLS TRIALS SUITES_REPEAT REAL_CALLS CMD_TIMEOUT; do
    case "${!v}" in
        ''|*[!0-9]*)
            echo "[FAIL] perf: invalid $v value: '${!v}'" >&2
            exit 2
            ;;
    esac
done
if [ "$REPEAT" -lt 1 ] || [ "$CALLS" -lt 1 ] || [ "$TRIALS" -lt 1 ] || \
   [ "$REAL_CALLS" -lt 1 ] || [ "$SUITES_REPEAT" -lt 0 ]; then
    echo "[FAIL] perf: invalid numeric option value" >&2
    exit 2
fi
if [ -n "$DYNAREC_FILTER" ] && [ "$DYNAREC_FILTER" != "0" ] &&
   [ "$DYNAREC_FILTER" != "1" ]; then
    echo "[FAIL] perf: invalid --dynarec '$DYNAREC_FILTER' (expected 0 or 1)" >&2
    exit 2
fi

if [ "$TAMPER" -eq 1 ]; then
    SKIP_SUITES=1
    if [ "$REAL_MODE" = "auto" ]; then
        REAL_MODE="off"
    fi
fi

if [ "$SELF_CHECK" -eq 1 ]; then
    tmp_self="$(mktemp -d "${TMPDIR:-/tmp}/weft-perf-self.XXXXXX")" || exit 1
    echo "[INFO] perf.self-check: running tampered expectation (must FAIL)"
    "$0" --tamper --trials 1 --calls 100 --repeat 1 --no-real-engine \
        --skip-suites --out "$tmp_self/out" >"$tmp_self/out.log" 2>&1
    rc=$?
    if [ "$rc" -eq 0 ]; then
        cat "$tmp_self/out.log"
        echo "[FAIL] perf.self-check: tampered run returned 0 (expected non-zero)"
        rm -rf "$tmp_self"
        exit 1
    fi
    if ! grep -q '^\[FAIL\]' "$tmp_self/out.log"; then
        cat "$tmp_self/out.log"
        echo "[FAIL] perf.self-check: tampered run emitted no [FAIL] marker"
        rm -rf "$tmp_self"
        exit 1
    fi
    rm -rf "$tmp_self"
    echo "[PASS] perf.self-check: tampered expectation failed as expected (rc=$rc)"
    exit 0
fi

if [ -z "$OUT_DIR" ]; then
    OUT_DIR="$BUILD_DIR/perf"
fi
mkdir -p "$OUT_DIR" || {
    echo "[FAIL] perf: cannot create output directory: $OUT_DIR" >&2
    exit 1
}
OUT_DIR="$(cd "$OUT_DIR" && pwd)"
LOG="$OUT_DIR/bench_calls.log"
TABLE="$OUT_DIR/bench_table.md"
: >"$LOG"

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-perf.XXXXXX")" || {
    echo "[FAIL] perf: mktemp failed" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

# Print and append a perf-level marker line to the log.
emit_line() {
    printf '%s\n' "$*" | tee -a "$LOG"
}
emit_info() {
    emit_line "[INFO] $*"
}
emit_pass() {
    emit_line "[PASS] $*"
}
emit_fail() {
    emit_line "[FAIL] $*"
}
emit_skip() {
    emit_line "[SKIP] $*"
}

emit_info "perf: date=$(date -Is)"
emit_info "perf: build=$BUILD_DIR"
emit_info "perf: host=$(uname -srm) | cc=$($CC_BIN --version 2>/dev/null | head -1)"
emit_info "perf: options repeat=$REPEAT calls=$CALLS trials=$TRIALS suites_repeat=$SUITES_REPEAT real=$REAL_MODE tamper=$TAMPER"

GUEST_SO="$TMP_DIR/guest_basic.so"
BENCH_HOST="$TMP_DIR/bench_host"
BENCH_REAL="$TMP_DIR/bench_real"

build_fixtures() {
    if [ ! -f "$REPO_ROOT/tests/initial/guest_basic.c" ]; then
        emit_fail "perf.compile: missing tests/initial/guest_basic.c"
        return 1
    fi
    if ! "$REPO_ROOT/tests/initial/build_guest.sh" \
        "$REPO_ROOT/tests/initial/guest_basic.c" "$GUEST_SO"; then
        emit_fail "perf.compile: failed to build x86_64 guest fixture"
        return 1
    fi
    if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I"$REPO_ROOT/include" \
        -c "$SCRIPT_DIR/bench_host.c" -o "$TMP_DIR/bench_host.o"; then
        emit_fail "perf.compile: bench_host.c syntax check failed"
        return 1
    fi
    if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I"$REPO_ROOT/include" \
        -c "$SCRIPT_DIR/bench_real.c" -o "$TMP_DIR/bench_real.o"; then
        emit_fail "perf.compile: bench_real.c syntax check failed"
        return 1
    fi
    if [ ! -s "$BUILD_DIR/libweft.so" ]; then
        return 0
    fi
    if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I"$REPO_ROOT/include" \
        "$SCRIPT_DIR/bench_host.c" \
        -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -Wl,--no-as-needed \
        -lweft -ldl -lpthread -o "$BENCH_HOST"; then
        emit_fail "perf.compile: failed to link bench_host against libweft.so"
        return 1
    fi
    if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I"$REPO_ROOT/include" \
        "$SCRIPT_DIR/bench_real.c" \
        -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -Wl,--no-as-needed \
        -lweft -ldl -lpthread -o "$BENCH_REAL"; then
        emit_fail "perf.compile: failed to link bench_real against libweft.so"
        return 1
    fi
    return 0
}

if ! build_fixtures; then
    emit_line "[FAIL] perf.bench_calls"
    exit 1
fi

if [ "$COMPILE_ONLY" -eq 1 ]; then
    emit_pass "perf.compile"
    exit 0
fi

if [ ! -s "$BUILD_DIR/libweft.so" ]; then
    emit_fail "perf.build: missing $BUILD_DIR/libweft.so"
    emit_line "[FAIL] perf.bench_calls"
    exit 1
fi
if [ ! -s "$BUILD_DIR/libweft-engine.so" ]; then
    emit_fail "perf.build: missing $BUILD_DIR/libweft-engine.so"
    emit_line "[FAIL] perf.bench_calls"
    exit 1
fi
if [ ! -x "$BENCH_HOST" ] || [ ! -x "$BENCH_REAL" ]; then
    emit_fail "perf.build: bench binaries were not built"
    emit_line "[FAIL] perf.bench_calls"
    exit 1
fi

RC_FAIL=0

TIMEOUT_BIN=""
if command -v timeout >/dev/null 2>&1; then
    TIMEOUT_BIN="timeout"
fi

run_with_timeout() {
    local secs="$1"
    shift
    if [ -n "$TIMEOUT_BIN" ]; then
        "$TIMEOUT_BIN" -k 5 "$secs" "$@"
    else
        "$@"
    fi
}

dynarec_modes() {
    if [ -n "$DYNAREC_FILTER" ]; then
        printf '%s\n' "$DYNAREC_FILTER"
    else
        printf '0\n1\n'
    fi
}

HOST_LOG_0="$OUT_DIR/bench_host_dyn0.log"
HOST_LOG_1="$OUT_DIR/bench_host_dyn1.log"
REAL_LOG_0="$OUT_DIR/bench_real_dyn0.log"
REAL_LOG_1="$OUT_DIR/bench_real_dyn1.log"
rm -f "$HOST_LOG_0" "$HOST_LOG_1" "$REAL_LOG_0" "$REAL_LOG_1"

for d in $(dynarec_modes); do
    host_log="$OUT_DIR/bench_host_dyn${d}.log"
    host_args=(--dynarec "$d" --guest "$GUEST_SO" --repeat "$REPEAT"
               --calls "$CALLS" --trials "$TRIALS")
    if [ "$NO_FORK" -eq 1 ]; then
        host_args+=(--no-fork)
    fi
    if [ "$TAMPER" -eq 1 ]; then
        host_args+=(--tamper)
    fi
    run_with_timeout "$CMD_TIMEOUT" "$BENCH_HOST" "${host_args[@]}" \
        >"$host_log" 2>&1
    rc=$?
    cat "$host_log" | tee -a "$LOG"
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        emit_fail "perf.host.dyn$d: timed out after ${CMD_TIMEOUT}s"
        RC_FAIL=$((RC_FAIL + 1))
    elif [ "$rc" -ne 0 ]; then
        if ! grep -q '^\[FAIL\]' "$host_log"; then
            emit_fail "perf.host.dyn$d: bench_host failed with exit code $rc"
        else
            emit_fail "perf.host.dyn$d: benchmark reported failures (exit code $rc)"
        fi
        RC_FAIL=$((RC_FAIL + 1))
    else
        emit_pass "perf.host.dyn$d: benchmark + ${REPEAT} load/call/unload stability cycles passed"
    fi
done

# Optional real browser engine benchmark.
if [ "$REAL_MODE" = "off" ]; then
    emit_info "perf.real: skipped (--no-real-engine)"
elif [ ! -e "$REAL_LIB" ]; then
    emit_skip "perf.real: real engine library not found: $REAL_LIB"
elif [ ! -r "$REAL_LIB" ]; then
    emit_skip "perf.real: real engine library is not readable: $REAL_LIB"
else
    mkdir -p "$TMP_DIR/real-home/.config" "$TMP_DIR/real-home/.cache"
    for d in $(dynarec_modes); do
        real_log="$OUT_DIR/bench_real_dyn${d}.log"
        (
            cd "$TMP_DIR" || exit 1
            env HOME="$TMP_DIR/real-home" \
                XDG_CONFIG_HOME="$TMP_DIR/real-home/.config" \
                XDG_CACHE_HOME="$TMP_DIR/real-home/.cache" \
                timeout -k 5 "$CMD_TIMEOUT" \
                "$BENCH_REAL" --dynarec "$d" --lib "$REAL_LIB" \
                --calls "$REAL_CALLS" --trials "$TRIALS"
        ) >"$real_log" 2>&1
        rc=$?
        cat "$real_log" | tee -a "$LOG"
        if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
            emit_fail "perf.real.dyn$d: timed out after ${CMD_TIMEOUT}s"
            RC_FAIL=$((RC_FAIL + 1))
        elif [ "$rc" -ne 0 ]; then
            if ! grep -q '^\[FAIL\]' "$real_log"; then
                emit_fail "perf.real.dyn$d: bench_real failed with exit code $rc"
            fi
            RC_FAIL=$((RC_FAIL + 1))
        fi
    done
fi

# Initial suite stability verification.
if [ "$SKIP_SUITES" -eq 1 ]; then
    emit_info "perf.initial: skipped (--skip-suites or --tamper)"
else
    full_log="$OUT_DIR/initial_run_all.log"
    run_with_timeout "$CMD_TIMEOUT" "$REPO_ROOT/tests/initial/run_all.sh" \
        >"$full_log" 2>&1
    rc=$?
    cat "$full_log" >>"$LOG"
    summary="$(grep '^Summary:' "$full_log" | tail -1 || true)"
    if [ "$rc" -eq 0 ] && ! grep -q '^\[FAIL\]' "$full_log" && \
       grep -q '^\[PASS\]' "$full_log"; then
        emit_pass "perf.initial.full: ${summary:-run_all passed}"
    else
        emit_fail "perf.initial.full: run_all failed (rc=$rc, ${summary:-no summary})"
        grep -E '^\[FAIL\]' "$full_log" | head -10 | while IFS= read -r line; do
            emit_line "  $line"
        done
        RC_FAIL=$((RC_FAIL + 1))
    fi

    KEY_SUITES=(basic abi callbacks loader threads signals memory fork exit
                negative registry deps_check isa)
    if [ "$SUITES_REPEAT" -gt 0 ]; then
        rep=1
        while [ "$rep" -le "$SUITES_REPEAT" ]; do
            rep_ok=1
            rep_pass=0
            for s in "${KEY_SUITES[@]}"; do
                if [ ! -x "$REPO_ROOT/tests/initial/suites/$s/run.sh" ]; then
                    emit_fail "perf.suite.$s.rep$rep: suite script missing"
                    rep_ok=0
                    RC_FAIL=$((RC_FAIL + 1))
                    continue
                fi
                suite_log="$TMP_DIR/suite_${s}_${rep}.log"
                run_with_timeout "$CMD_TIMEOUT" \
                    "$REPO_ROOT/tests/initial/suites/$s/run.sh" \
                    >"$suite_log" 2>&1
                src=$?
                cat "$suite_log" >>"$LOG"
                if [ "$src" -eq 0 ] && ! grep -q '^\[FAIL\]' "$suite_log" && \
                   grep -qE '^\[(PASS|SKIP)\]' "$suite_log"; then
                    rep_pass=$((rep_pass + 1))
                else
                    emit_fail "perf.suite.$s.rep$rep: failed (rc=$src)"
                    grep -E '^\[FAIL\]' "$suite_log" | head -5 | while IFS= read -r line; do
                        emit_line "  $line"
                    done
                    rep_ok=0
                    RC_FAIL=$((RC_FAIL + 1))
                fi
            done
            if [ "$rep_ok" -eq 1 ]; then
                emit_pass "perf.initial.key_suites.rep$rep: ${rep_pass}/${#KEY_SUITES[@]} suites passed"
            else
                emit_fail "perf.initial.key_suites.rep$rep: ${rep_pass}/${#KEY_SUITES[@]} suites passed"
            fi
            rep=$((rep + 1))
        done
    fi
fi

bench_field() {
    local file="$1"
    local case_name="$2"
    local field="$3"
    if [ ! -s "$file" ]; then
        return 0
    fi
    grep '^\[BENCH\]' "$file" 2>/dev/null | \
        grep -F " case=${case_name} " | \
        sed -n "s/.* ${field}=\\([^ ]*\\).*/\\1/p" | head -1
}

table_row() {
    local label="$1"
    local case_name="$2"
    local field="$3"
    local suffix="$4"
    local v0 v1
    v0="$(bench_field "$HOST_LOG_0" "$case_name" "$field")"
    v1="$(bench_field "$HOST_LOG_1" "$case_name" "$field")"
    [ -n "$v0" ] || v0="-"
    [ -n "$v1" ] || v1="-"
    if [ "$v0" != "-" ] && [ "$v0" != "" ]; then
        v0="${v0}${suffix}"
    fi
    if [ "$v1" != "-" ] && [ "$v1" != "" ]; then
        v1="${v1}${suffix}"
    fi
    printf '| %s | %s | %s |\n' "$label" "$v0" "$v1"
}

real_row() {
    local label="$1"
    local case_name="$2"
    local field="$3"
    local suffix="$4"
    local v0 v1
    v0="$(bench_field "$REAL_LOG_0" "$case_name" "$field")"
    v1="$(bench_field "$REAL_LOG_1" "$case_name" "$field")"
    [ -n "$v0" ] || v0="-"
    [ -n "$v1" ] || v1="-"
    if [ "$v0" != "-" ] && [ "$v0" != "" ]; then
        v0="${v0}${suffix}"
    fi
    if [ "$v1" != "-" ] && [ "$v1" != "" ]; then
        v1="${v1}${suffix}"
    fi
    printf '| %s | %s | %s |\n' "$label" "$v0" "$v1"
}

raw_info_value() {
    local file="$1"
    local field="$2"
    if [ ! -s "$file" ]; then
        return 0
    fi
    sed -n "s/.* ${field}=\\([^ ]*\\).*/\\1/p" "$file" | head -1
}

{
    echo "# Weft performance benchmark"
    echo
    echo "- Date: $(date -Is)"
    echo "- Host: $(uname -srm)"
    echo "- Compiler: $($CC_BIN --version 2>/dev/null | head -1)"
    echo "- Build: $BUILD_DIR (libweft.so + libweft-engine.so)"
    echo "- Options: repeat=$REPEAT calls=$CALLS trials=$TRIALS real=$REAL_MODE"
    echo "- Note: latency values are wall-clock (CLOCK_MONOTONIC) over repeated"
    echo "  trials, reported as median (min-max); run-to-run noise and CPU frequency"
    echo "  scaling apply. Guest fixture: tests/initial/guest_basic.c."
    echo
    echo "## Guest call latency / startup / RSS / stability"
    echo
    echo "| metric | interpreter (weft_config.dynarec=0) | dynarec (weft_config.dynarec=1) |"
    echo "| --- | --- | --- |"
    table_row "add(3,4) median ns/call" "call.add" "median_ns" ""
    table_row "add(3,4) mean ns/call" "call.add" "mean_ns" ""
    table_row "hello() median ns/call" "call.hello" "median_ns" ""
    table_row "hello() mean ns/call" "call.hello" "mean_ns" ""
    table_row "startup weft_load->dlopen->stub->unload median" "startup" "median_ms" " ms"
    table_row "startup mean" "startup" "mean_ms" " ms"
    table_row "startup first trial (cold engine init)" "startup" "first_ms" " ms"
    table_row "RSS growth after 1000 calls" "rss" "growth_1k_kb" " KiB"
    table_row "RSS growth after 10000 calls" "rss" "growth_10k_kb" " KiB"
    table_row "stability (${REPEAT} cycles) elapsed" "stability" "elapsed_ms" " ms"
    table_row "stability RSS growth" "stability" "rss_growth_kb" " KiB"
    echo
    echo "Stability fd/child counts:"
    for d in 0 1; do
        hl="$OUT_DIR/bench_host_dyn${d}.log"
        if [ -s "$hl" ]; then
            line="$(grep '^\[BENCH\].* case=stability ' "$hl" | head -1)"
            echo "- dyn${d}: ${line#\[BENCH\] }"
        fi
    done
    if [ -s "$REAL_LOG_0" ] || [ -s "$REAL_LOG_1" ]; then
        echo
        echo "## Optional real browser engine (get_param_by_id + browser_engine_free)"
        echo
        echo "| metric | interpreter (weft_config.dynarec=0) | dynarec (weft_config.dynarec=1) |"
        echo "| --- | --- | --- |"
        real_row "get_param_by_id+free median ns/pair" "real.call.get_param_free" "median_ns" ""
        real_row "get_param_by_id+free mean ns/pair" "real.call.get_param_free" "mean_ns" ""
        real_row "RSS growth after 1000 pairs" "real.rss" "growth_kb" " KiB"
    else
        echo
        echo "## Optional real browser engine"
        echo
        echo "- SKIPPED (library not present, or --no-real-engine)."
    fi
    echo
    echo "## Initial suite stability runs"
    echo
    if [ "$SKIP_SUITES" -eq 1 ]; then
        echo "- Skipped (--skip-suites or --tamper)."
    else
        full_summary="$(grep '^Summary:' "$full_log" 2>/dev/null | tail -1 || true)"
        echo "- Full tests/initial/run_all.sh once: ${full_summary:-see initial_run_all.log}"
        echo "- Key suites repeated ${SUITES_REPEAT} time(s): ${KEY_SUITES[*]}"
        echo "- Per-run guest call/load/unload cycles: ${REPEAT} per dynarec mode (see stability line above)."
    fi
} >"$TABLE"

echo
cat "$TABLE" | tee -a "$LOG"
echo

PASS_MARKERS=$(grep -c '^\[PASS\]' "$LOG" || true)
FAIL_MARKERS=$(grep -c '^\[FAIL\]' "$LOG" || true)
SKIP_MARKERS=$(grep -c '^\[SKIP\]' "$LOG" || true)

emit_line "perf summary: pass_markers=$PASS_MARKERS fail_markers=$FAIL_MARKERS skip_markers=$SKIP_MARKERS rc_failures=$RC_FAIL"
emit_info "perf: logs=$LOG table=$TABLE"

if [ "$FAIL_MARKERS" -gt 0 ] || [ "$RC_FAIL" -gt 0 ]; then
    emit_fail "perf.bench_calls"
    exit 1
fi
if [ "$PASS_MARKERS" -eq 0 ]; then
    emit_fail "perf.bench_calls: no passing checks recorded"
    exit 1
fi
emit_pass "perf.bench_calls"
exit 0
