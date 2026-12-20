#!/usr/bin/env bash
# Run all Weft initial suites (tests/initial/suites/*/run.sh).
#
# Serialized output is inspected for [PASS]/[FAIL] markers so failures are
# reported even if a suite script forgets to propagate a non-zero exit code.
#
# Usage:
#   tests/initial/run_all.sh [options] [suite ...]
#
# Options:
#   --self-check       Run the dummy suite positively and a tampered-expectation
#                      negative self-check; exit 0 only if positive PASSes and
#                      negative FAILs.
#   --no-fork          Export WEFT_NO_FORK=1 for debugging; pass --no-fork to
#                      suites that understand it.
#   --compile-only     Ask every suite to only compile its fixtures (--compile).
#   --all              Final acceptance mode: run all suites plus compat,
#                      real-engine smoke, perf, packaging verification and the
#                      legacy exit red-evidence check (missing environment ->
#                      explicit [SKIP] where appropriate).
#   --dynarec 0|1|both Run suites with weft_config.dynarec forced via a
#                      temporary LD_PRELOAD interposer (only for weft_load(NULL)
#                      or cfg->dynarec == -1; explicit config is untouched).
#                      "both" runs the full suite set twice (0 then 1).
#   --with-soak        In --all mode, also run the real-engine 30s Xvfb soak.
#   --soak-duration N  Soak duration seconds for --with-soak (default 30).
#   --suite-timeout N  Per-suite timeout seconds (default WEFT_SUITE_TIMEOUT or 180).
#   --extra-timeout N  Per-extra-check timeout seconds for --all (default 600).
#   -h, --help         Show this help.
#
# Environment:
#   WEFT_BUILD_DIR    Build directory (default: <repo>/build).
#   WEFT_NO_FORK      Set to 1 to run suites without fork isolation where
#                     supported.
#   WEFT_SUITE_TIMEOUT per-suite timeout seconds (default 180).
#   WEFT_EXTRA_TIMEOUT per-extra timeout seconds for --all (default 600).
#   EXPECT_OVERRIDE   Forwarded to suites; used by dummy suite to tamper an
#                     expected value.
#
# Suite contract:
#   - Return 0 on success, non-zero on failure.
#   - Print [PASS] lines for passing checks and [FAIL] lines for failures.
#   - Accept --compile to compile fixtures without executing them.
#   - Optionally honor WEFT_NO_FORK/--no-fork for debugging.

set -u

LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SUITES_DIR="$SCRIPT_DIR/suites"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
WEFT_BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
export WEFT_BUILD_DIR
CC_BIN="${CC:-cc}"

SELF_CHECK=0
NO_FORK=0
COMPILE_ONLY=0
HELP=0
ALL_MODE=0
DYNAREC_MODE=""
WITH_SOAK=0
SOAK_DURATION=30
SUITE_TIMEOUT="${WEFT_SUITE_TIMEOUT:-180}"
EXTRA_TIMEOUT="${WEFT_EXTRA_TIMEOUT:-600}"
SELECTORS=()

usage() {
    awk 'NR == 1 { next } /^#/ { sub(/^# ?/, ""); print; next } { exit }' "$0"
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --self-check)
            SELF_CHECK=1
            ;;
        --no-fork)
            NO_FORK=1
            ;;
        --compile-only)
            COMPILE_ONLY=1
            ;;
        --all)
            ALL_MODE=1
            ;;
        --dynarec)
            DYNAREC_MODE="${2:-}"
            shift
            ;;
        --dynarec=*)
            DYNAREC_MODE="${1#--dynarec=}"
            ;;
        --with-soak|--soak)
            WITH_SOAK=1
            ;;
        --soak-duration)
            SOAK_DURATION="${2:-}"
            shift
            ;;
        --soak-duration=*)
            SOAK_DURATION="${1#--soak-duration=}"
            ;;
        --suite-timeout)
            SUITE_TIMEOUT="${2:-}"
            shift
            ;;
        --suite-timeout=*)
            SUITE_TIMEOUT="${1#--suite-timeout=}"
            ;;
        --extra-timeout)
            EXTRA_TIMEOUT="${2:-}"
            shift
            ;;
        --extra-timeout=*)
            EXTRA_TIMEOUT="${1#--extra-timeout=}"
            ;;
        -h|--help)
            HELP=1
            ;;
        --)
            shift
            while [ "$#" -gt 0 ]; do
                SELECTORS+=("$1")
                shift
            done
            break
            ;;
        -*)
            echo "[FAIL] run_all: unknown option: $1" >&2
            exit 2
            ;;
        *)
            SELECTORS+=("$1")
            ;;
    esac
    shift
done

if [ "$HELP" -eq 1 ]; then
    usage
    exit 0
fi

case "$DYNAREC_MODE" in
    ""|0|1|both)
        ;;
    *)
        echo "[FAIL] run_all: invalid --dynarec '$DYNAREC_MODE' (expected 0, 1 or both)" >&2
        exit 2
        ;;
esac
for _v in SUITE_TIMEOUT EXTRA_TIMEOUT SOAK_DURATION; do
    case "${!_v}" in
        ''|*[!0-9]*|0)
            echo "[FAIL] run_all: invalid $_v value: '${!_v}'" >&2
            exit 2
            ;;
    esac
done

if [ "$NO_FORK" -eq 1 ]; then
    export WEFT_NO_FORK=1
fi
if [ "$COMPILE_ONLY" -eq 1 ]; then
    export WEFT_COMPILE_ONLY=1
fi

if [ ! -d "$SUITES_DIR" ]; then
    echo "[FAIL] run_all: suites directory not found: $SUITES_DIR" >&2
    exit 1
fi

discover_suites() {
    local f name
    for f in "$SUITES_DIR"/*/run.sh; do
        [ -f "$f" ] || continue
        name="$(basename "$(dirname "$f")")"
        printf '%s\t%s\n' "$name" "$f"
    done
}

resolve_selector() {
    local sel="$1"
    if [ -f "$sel" ]; then
        printf '%s\n' "$sel"
        return 0
    fi
    if [ -f "$sel/run.sh" ]; then
        printf '%s\n' "$sel/run.sh"
        return 0
    fi
    if [ -f "$SUITES_DIR/$sel/run.sh" ]; then
        printf '%s\n' "$SUITES_DIR/$sel/run.sh"
        return 0
    fi
    echo "[FAIL] run_all: suite not found: $sel" >&2
    return 1
}

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-run-all.XXXXXX")" || {
    echo "[FAIL] run_all.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
ACTIVE_SUITE_PID=""
cleanup() {
    trap - EXIT INT TERM
    if [ -n "${ACTIVE_SUITE_PID:-}" ]; then
        kill -TERM "-$ACTIVE_SUITE_PID" 2>/dev/null || true
        sleep 0.2
        kill -KILL "-$ACTIVE_SUITE_PID" 2>/dev/null || true
        wait "$ACTIVE_SUITE_PID" 2>/dev/null || true
        ACTIVE_SUITE_PID=""
    fi
    [ -n "${TMP_DIR:-}" ] && rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

# Run one suite, tee its output, and count markers.
# Sets global RUN_RC, RUN_PASS_COUNT, RUN_FAIL_COUNT, RUN_SKIP_COUNT, RUN_LOG.
# CURRENT_DYNAREC ("" or "0"/"1") selects the temporary interposer.
CURRENT_DYNAREC=""
INTERPOSER_SO=""
run_suite() {
    local suite_name="$1"
    local suite_run="$2"
    shift 2
    local -a extra_args=("$@")
    local -a preload_cmd=()

    RUN_LOG="$TMP_DIR/${suite_name}.log"
    RUN_RC=0
    RUN_PASS_COUNT=0
    RUN_FAIL_COUNT=0
    RUN_SKIP_COUNT=0

    if [ -n "$CURRENT_DYNAREC" ]; then
        preload_cmd=(env
            "LD_PRELOAD=$INTERPOSER_SO"
            "WEFT_RUN_ALL_FORCE_DYNAREC=$CURRENT_DYNAREC"
            "WEFT_RUN_ALL_LIBWEFT=$WEFT_BUILD_DIR/libweft.so")
    fi

    if [ ! -x "$suite_run" ]; then
        # Allow non-executable scripts during development, but warn.
        if [ -f "$suite_run" ]; then
            echo "[FAIL] $suite_name: run.sh is not executable: $suite_run"
            RUN_RC=126
            RUN_FAIL_COUNT=1
            return 1
        fi
        echo "[FAIL] $suite_name: run.sh not found: $suite_run"
        RUN_RC=127
        RUN_FAIL_COUNT=1
        return 1
    fi

    local suite_tmp="$TMP_DIR/suite-tmp/${suite_name}.$$"
    mkdir -p "$suite_tmp"
    local -a run_cmd=()
    if [ "${#preload_cmd[@]}" -gt 0 ]; then
        run_cmd=("${preload_cmd[@]}" "TMPDIR=$suite_tmp" "$suite_run" "${extra_args[@]}")
    else
        run_cmd=(env "TMPDIR=$suite_tmp" "$suite_run" "${extra_args[@]}")
    fi

    if command -v setsid >/dev/null 2>&1; then
        # Launch the suite as a new session/process-group leader so a timeout
        # can terminate the suite and all descendants (including helper/guest
        # processes) without leaving orphans behind.
        setsid "${run_cmd[@]}" >"$RUN_LOG" 2>&1 &
        local suite_pid=$!
        ACTIVE_SUITE_PID="$suite_pid"
        local start_ms now_ms limit_ms timed_out=0
        start_ms="$(date +%s%3N)"
        limit_ms=$((SUITE_TIMEOUT * 1000))
        while kill -0 "$suite_pid" 2>/dev/null; do
            now_ms="$(date +%s%3N)"
            if [ $((now_ms - start_ms)) -ge "$limit_ms" ]; then
                timed_out=1
                break
            fi
            sleep 0.1
        done
        if [ "$timed_out" -eq 1 ]; then
            kill -TERM "-$suite_pid" 2>/dev/null || true
            sleep 0.5
            kill -KILL "-$suite_pid" 2>/dev/null || true
            wait "$suite_pid" 2>/dev/null || true
            RUN_RC=124
        else
            wait "$suite_pid"
            RUN_RC=$?
        fi
        ACTIVE_SUITE_PID=""
    elif command -v timeout >/dev/null 2>&1; then
        timeout -k 5 "$SUITE_TIMEOUT" "${run_cmd[@]}" >"$RUN_LOG" 2>&1
        RUN_RC=$?
    else
        "${run_cmd[@]}" >"$RUN_LOG" 2>&1
        RUN_RC=$?
    fi
    if [ "$RUN_RC" -eq 124 ] || [ "$RUN_RC" -eq 137 ]; then
        echo "[FAIL] $suite_name: timeout after ${SUITE_TIMEOUT}s" >>"$RUN_LOG"
    fi

    cat "$RUN_LOG"
    if [ -s "$RUN_LOG" ] && [ "$(tail -c 1 "$RUN_LOG" | wc -l)" -eq 0 ]; then
        printf '\n'
    fi

    RUN_PASS_COUNT="$(grep -c '^\[PASS\]' "$RUN_LOG" || true)"
    RUN_FAIL_COUNT="$(grep -c '^\[FAIL\]' "$RUN_LOG" || true)"
    RUN_SKIP_COUNT="$(grep -c '^\[SKIP\]' "$RUN_LOG" || true)"
    rm -rf "$suite_tmp"
    if suite_failed "$RUN_RC" "$RUN_PASS_COUNT" "$RUN_FAIL_COUNT" "$RUN_SKIP_COUNT"; then
        return 1
    fi
    return 0
}

# Determine failure considering exit code and markers.
# A suite with only [SKIP] lines is accepted; a silent suite (no PASS/SKIP)
# is treated as a failure to avoid false green runs.
suite_failed() {
    local rc="$1" pass="$2" fail="$3" skip="${4:-0}"
    if [ "$rc" -ne 0 ]; then
        return 0
    fi
    if [ "$fail" -gt 0 ]; then
        return 0
    fi
    if [ "$pass" -eq 0 ] && [ "$skip" -eq 0 ]; then
        return 0
    fi
    return 1
}

if [ "$SELF_CHECK" -eq 1 ]; then
    # Real-suite tamper checks below need a working compiler/zig and both
    # build artifacts.  Validate these before running so missing dependencies
    # fail audibly instead of being misclassified as a successful tamper FAIL.
    self_check_missing=()
    if ! command -v "$CC_BIN" >/dev/null 2>&1; then
        self_check_missing+=("host C compiler not found: $CC_BIN")
    fi
    SELF_CHECK_ZIG="${ZIG:-zig}"
    if ! command -v "$SELF_CHECK_ZIG" >/dev/null 2>&1; then
        self_check_missing+=("zig compiler not found: $SELF_CHECK_ZIG (set ZIG)")
    fi
    if [ ! -s "$WEFT_BUILD_DIR/libweft.so" ]; then
        self_check_missing+=("missing or empty $WEFT_BUILD_DIR/libweft.so")
    fi
    if [ ! -s "$WEFT_BUILD_DIR/libweft-engine.so" ]; then
        self_check_missing+=("missing or empty $WEFT_BUILD_DIR/libweft-engine.so")
    fi
    if [ "${#self_check_missing[@]}" -ne 0 ]; then
        echo "[FAIL] self-check: required dependencies missing for real suite --tamper checks:" >&2
        for missing_dep in "${self_check_missing[@]}"; do
            echo "[FAIL] self-check:   $missing_dep" >&2
        done
        exit 1
    fi

    DUMMY_RUN="$SUITES_DIR/dummy/run.sh"
    if [ ! -x "$DUMMY_RUN" ]; then
        echo "[FAIL] self-check: dummy suite is missing or not executable: $DUMMY_RUN"
        exit 1
    fi

    # 1. Positive check: dummy suite must pass and emit [PASS].
    run_suite "dummy" "$DUMMY_RUN"
    pos_rc="$RUN_RC"
    pos_pass="$RUN_PASS_COUNT"
    pos_fail="$RUN_FAIL_COUNT"
    pos_log="$TMP_DIR/dummy-positive.log"
    cp "$RUN_LOG" "$pos_log" 2>/dev/null || true

    if suite_failed "$pos_rc" "$pos_pass" "$pos_fail" || \
       ! grep -q '^\[PASS\]' "$pos_log" || \
       grep -q '^\[FAIL\]' "$pos_log"; then
        echo "[FAIL] self-check: positive dummy suite did not pass (rc=$pos_rc, pass=$pos_pass, fail=$pos_fail)"
        exit 1
    fi
    echo "[PASS] self-check: positive dummy suite passed (pass=$pos_pass)"

    # 2. Negative self-check: tampered expectation must FAIL and return non-0.
    run_suite "dummy-tamper" "$DUMMY_RUN" --tamper
    neg_rc="$RUN_RC"
    neg_pass="$RUN_PASS_COUNT"
    neg_fail="$RUN_FAIL_COUNT"
    neg_log="$TMP_DIR/dummy-tamper.log"
    cp "$RUN_LOG" "$neg_log" 2>/dev/null || true

    if [ "$neg_rc" -eq 0 ]; then
        echo "[FAIL] self-check: tampered dummy suite returned 0 (expected non-zero)"
        exit 1
    fi
    if ! grep -q '^\[FAIL\]' "$neg_log"; then
        echo "[FAIL] self-check: tampered dummy suite did not emit [FAIL]"
        exit 1
    fi
    echo "[PASS] self-check: tampered dummy suite failed as expected (rc=$neg_rc, fail=$neg_fail)"

    # 2b. Real-suite negative self-checks: each real suite's --tamper mode
    # must actually build and reach its injected tamper assertion, emit that
    # specific [FAIL], and return non-zero. Compile/link/setup failures or
    # unknown-argument exits (e.g. rc=2/127) are NOT acceptable tamper PASSes.
    tamper_expected_pattern() {
        case "$1" in
            abi)
                printf '%s\n' '^\[FAIL\] abi\.sum_i2:.*expected 8'
                ;;
            callbacks)
                printf '%s\n' '^\[FAIL\] callbacks\.scalar:.*expected 26'
                ;;
            loader)
                printf '%s\n' '^\[FAIL\] loader\.tamper: intentional negative self-check failure'
                ;;
            deps_check)
                printf '%s\n' '^\[FAIL\] deps_check\.(bad_symbol|bad_dependency|negative_self_check): tamper:'
                ;;
            *)
                return 1
                ;;
        esac
    }

    for tamper_name in abi callbacks loader deps_check; do
        tamper_run="$SUITES_DIR/$tamper_name/run.sh"
        if [ ! -x "$tamper_run" ]; then
            echo "[FAIL] self-check: real suite missing or not executable: $tamper_run"
            exit 1
        fi
        run_suite "real-tamper-$tamper_name" "$tamper_run" --tamper
        tamper_rc="$RUN_RC"
        tamper_pass="$RUN_PASS_COUNT"
        tamper_fail="$RUN_FAIL_COUNT"
        tamper_skip="$RUN_SKIP_COUNT"
        tamper_log="$TMP_DIR/real-tamper-${tamper_name}.log"
        tamper_pattern="$(tamper_expected_pattern "$tamper_name")"
        if [ "$tamper_rc" -eq 0 ]; then
            echo "[FAIL] self-check: real suite $tamper_name --tamper returned 0 (expected non-zero)"
            exit 1
        fi
        case "$tamper_rc" in
            2|124|126|127|137)
                echo "[FAIL] self-check: real suite $tamper_name --tamper exited rc=$tamper_rc (argument/timeout/exec failure, not a tamper business FAIL)"
                exit 1
                ;;
        esac
        if [ "$tamper_fail" -eq 0 ] && ! grep -q '^\[FAIL\]' "$tamper_log"; then
            echo "[FAIL] self-check: real suite $tamper_name --tamper emitted no [FAIL] (rc=$tamper_rc)"
            exit 1
        fi
        if grep -qE '^\[FAIL\] (abi|callbacks|loader|deps_check)\.(compile|link|setup|args|fixture)[^:]*:' "$tamper_log" || \
           grep -qiE 'compiler not found|failed to compile|failed to link|missing .*libweft' "$tamper_log"; then
            echo "[FAIL] self-check: real suite $tamper_name --tamper failed during setup/compile/link, not at its tamper assertion (rc=$tamper_rc)"
            exit 1
        fi
        if ! grep -qE "$tamper_pattern" "$tamper_log"; then
            echo "[FAIL] self-check: real suite $tamper_name --tamper did not emit expected tamper failure /$tamper_pattern/ (rc=$tamper_rc, fail=$tamper_fail)"
            exit 1
        fi
        if ! suite_failed "$tamper_rc" "$tamper_pass" "$tamper_fail" "$tamper_skip"; then
            echo "[FAIL] self-check: runner accepted failed real suite $tamper_name --tamper (rc=$tamper_rc pass=$tamper_pass fail=$tamper_fail)"
            exit 1
        fi
        echo "[PASS] self-check: real suite $tamper_name --tamper failed as expected (rc=$tamper_rc, fail=$tamper_fail)"
    done

    # 3. Marker-only negative self-checks for suite_failed().
    mk_fake_suite() {
        local path="$1" body="$2"
        printf '#!/usr/bin/env bash\n%s\n' "$body" >"$path"
        chmod +x "$path"
    }
    FAKE_DIR="$TMP_DIR/fake-suites"
    mkdir -p "$FAKE_DIR"
    mk_fake_suite "$FAKE_DIR/exit0_fail.sh" 'echo "[FAIL] fake.case: deliberate"; exit 0'
    mk_fake_suite "$FAKE_DIR/exit0_empty.sh" 'exit 0'
    mk_fake_suite "$FAKE_DIR/all_skip.sh" 'echo "[SKIP] fake.case: not applicable"; exit 0'
    mk_fake_suite "$FAKE_DIR/hang.sh" 'sleep 5'

    for fake in exit0_fail exit0_empty; do
        run_suite "fake-$fake" "$FAKE_DIR/$fake.sh" >/dev/null 2>&1
        if suite_failed "$RUN_RC" "$RUN_PASS_COUNT" "$RUN_FAIL_COUNT" "$RUN_SKIP_COUNT"; then
            echo "[PASS] self-check: runner rejects $fake"
        else
            echo "[FAIL] self-check: runner accepted $fake (rc=$RUN_RC pass=$RUN_PASS_COUNT fail=$RUN_FAIL_COUNT skip=$RUN_SKIP_COUNT)"
            exit 1
        fi
    done

    run_suite "fake-all_skip" "$FAKE_DIR/all_skip.sh" >/dev/null 2>&1
    if suite_failed "$RUN_RC" "$RUN_PASS_COUNT" "$RUN_FAIL_COUNT" "$RUN_SKIP_COUNT"; then
        echo "[FAIL] self-check: runner rejected an all-SKIP suite"
        exit 1
    else
        echo "[PASS] self-check: runner accepts all-SKIP suite"
    fi

    if command -v timeout >/dev/null 2>&1; then
        OLD_SUITE_TIMEOUT="$SUITE_TIMEOUT"
        SUITE_TIMEOUT=1
        run_suite "fake-hang" "$FAKE_DIR/hang.sh" >/dev/null 2>&1
        SUITE_TIMEOUT="$OLD_SUITE_TIMEOUT"
        if [ "$RUN_RC" -ne 0 ]; then
            echo "[PASS] self-check: runner times out hanging suite"
        else
            echo "[FAIL] self-check: runner did not time out hanging suite"
            exit 1
        fi
    else
        echo "[SKIP] self-check: timeout command unavailable; skipping hang check"
    fi

    echo "[PASS] self-check: runner detects both pass and tampered failure"
    exit 0
fi

# Build the temporary weft_load interposer used by --dynarec. It lives only in
# TMP_DIR (removed on exit), is preloaded per suite via `env LD_PRELOAD=...`,
# and only overrides weft_load(NULL) or cfg->dynarec == -1. Explicit configs
# (including invalid dynarec values tested by negative suites) pass through.
if [ -n "$DYNAREC_MODE" ]; then
    INTERPOSER_SRC="$TMP_DIR/weft_force_dynarec.c"
    INTERPOSER_SO="$TMP_DIR/libweft_force_dynarec.so"
    cat >"$INTERPOSER_SRC" <<'EOF'
#define _GNU_SOURCE 1
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "weft.h"

typedef weft_ctx *(*weft_load_fn)(const weft_config *);

static weft_load_fn resolve_real_weft_load(void)
{
    static weft_load_fn fn = NULL;
    if (fn != NULL) {
        return fn;
    }
    fn = (weft_load_fn)(uintptr_t)dlsym(RTLD_NEXT, "weft_load");
    if (fn == NULL) {
        const char *lib = getenv("WEFT_RUN_ALL_LIBWEFT");
        if (lib != NULL && lib[0] != '\0') {
            void *h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
            if (h != NULL) {
                fn = (weft_load_fn)(uintptr_t)dlsym(h, "weft_load");
            }
        }
    }
    return fn;
}

weft_ctx *weft_load(const weft_config *cfg)
{
    weft_load_fn real = resolve_real_weft_load();
    const char *force = getenv("WEFT_RUN_ALL_FORCE_DYNAREC");
    int forced = -1;

    if (real == NULL) {
        return NULL;
    }
    if (force != NULL && (strcmp(force, "0") == 0 || strcmp(force, "1") == 0)) {
        forced = force[0] - '0';
    }
    if (forced >= 0) {
        if (cfg == NULL) {
            weft_config local;
            memset(&local, 0, sizeof(local));
            local.dynarec = forced;
            fprintf(stderr,
                    "[INFO] dynarec_interposer: prog=%s source=default "
                    "dynarec=%d\n",
                    program_invocation_short_name, forced);
            return real(&local);
        }
        if (cfg->dynarec == -1) {
            weft_config local = *cfg;
            local.dynarec = forced;
            fprintf(stderr,
                    "[INFO] dynarec_interposer: prog=%s source=cfg-1 "
                    "dynarec=%d\n",
                    program_invocation_short_name, forced);
            return real(&local);
        }
    }
    return real(cfg);
}
EOF
    if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -fPIC -shared \
        -I"$REPO_ROOT/include" "$INTERPOSER_SRC" -ldl -o "$INTERPOSER_SO"; then
        echo "[FAIL] run_all: failed to build temporary dynarec interposer" >&2
        exit 1
    fi
    # libweft resolves libweft-engine.so next to dladdr(&weft_load), which is
    # the interposer .so when weft_load is interposed. Place a symlink beside
    # the temporary interposer so engine resolution still finds the real build.
    if [ -s "$WEFT_BUILD_DIR/libweft-engine.so" ]; then
        ln -sf "$WEFT_BUILD_DIR/libweft-engine.so" "$TMP_DIR/libweft-engine.so"
    fi
fi

# Select suites.
SUITE_ENTRIES=()
if [ "${#SELECTORS[@]}" -eq 0 ]; then
    while IFS=$'\t' read -r name path; do
        [ -n "$name" ] || continue
        SUITE_ENTRIES+=("$name"$'\t'"$path")
    done < <(discover_suites)
else
    for sel in "${SELECTORS[@]}"; do
        run_path="$(resolve_selector "$sel")"
        if [ -z "$run_path" ]; then
            exit 1
        fi
        if [ -f "$sel/run.sh" ]; then
            name="$(basename "$sel")"
        elif [ -f "$SUITES_DIR/$sel/run.sh" ]; then
            name="$sel"
        else
            name="$(basename "$(dirname "$run_path")")"
        fi
        SUITE_ENTRIES+=("$name"$'\t'"$run_path")
    done
fi

if [ "${#SUITE_ENTRIES[@]}" -eq 0 ]; then
    echo "[FAIL] run_all: no suites discovered under $SUITES_DIR" >&2
    exit 1
fi

MODES=()
case "$DYNAREC_MODE" in
    "")
        MODES=("")
        ;;
    0|1)
        MODES=("$DYNAREC_MODE")
        ;;
    both)
        MODES=("0" "1")
        ;;
esac

TOTAL=0
PASSED=0
FAILED=0
OVERALL_RUNS=0
FAILED_NAMES=()

for dm in "${MODES[@]}"; do
    CURRENT_DYNAREC="$dm"
    MODE_TOTAL=0
    MODE_PASSED=0
    MODE_FAILED=0
    MODE_FAILED_NAMES=()
    MODE_LABEL="default"
    if [ -n "$dm" ]; then
        MODE_LABEL="dynarec=$dm"
    fi
    echo "[INFO] run_all: mode $MODE_LABEL (${#SUITE_ENTRIES[@]} suite(s))"
    if [ -n "$dm" ]; then
        echo "[INFO] run_all: forcing weft_config.dynarec=$dm via temporary LD_PRELOAD interposer (weft_load(NULL)/dynarec=-1 only)"
    fi

    for entry in "${SUITE_ENTRIES[@]}"; do
        suite_name="${entry%%$'\t'*}"
        suite_path="${entry#*$'\t'}"
        MODE_TOTAL=$((MODE_TOTAL + 1))
        TOTAL=$((TOTAL + 1))

        extra=()
        if [ "$NO_FORK" -eq 1 ]; then
            extra+=(--no-fork)
        fi
        if [ "$COMPILE_ONLY" -eq 1 ]; then
            extra+=(--compile)
        fi

        run_suite "$suite_name" "$suite_path" "${extra[@]}"
        suite_run_rc=$?

        if [ "$suite_run_rc" -ne 0 ] || \
           suite_failed "$RUN_RC" "$RUN_PASS_COUNT" "$RUN_FAIL_COUNT" "$RUN_SKIP_COUNT"; then
            echo "[FAIL] suite $suite_name failed (rc=$RUN_RC, pass=$RUN_PASS_COUNT, fail=$RUN_FAIL_COUNT, skip=$RUN_SKIP_COUNT)"
            MODE_FAILED=$((MODE_FAILED + 1))
            MODE_FAILED_NAMES+=("$suite_name")
            FAILED=$((FAILED + 1))
        else
            echo "[PASS] suite $suite_name passed (pass=$RUN_PASS_COUNT, skip=$RUN_SKIP_COUNT)"
            MODE_PASSED=$((MODE_PASSED + 1))
            PASSED=$((PASSED + 1))
        fi
    done

    OVERALL_RUNS=$((OVERALL_RUNS + MODE_TOTAL))
    if [ "${#MODES[@]}" -eq 1 ]; then
        echo "Summary: $MODE_PASSED/$MODE_TOTAL suites passed, $MODE_FAILED failed"
        for n in "${MODE_FAILED_NAMES[@]}"; do
            FAILED_NAMES+=("$n")
        done
    else
        echo "Summary[$MODE_LABEL]: $MODE_PASSED/$MODE_TOTAL suites passed, $MODE_FAILED failed"
        for n in "${MODE_FAILED_NAMES[@]}"; do
            FAILED_NAMES+=("$n(${MODE_LABEL})")
        done
    fi
done
CURRENT_DYNAREC=""

if [ "${#MODES[@]}" -gt 1 ]; then
    echo "Summary: $((OVERALL_RUNS - FAILED))/$OVERALL_RUNS suite-runs passed across ${#MODES[@]} dynarec modes, $FAILED failed"
fi

# Final acceptance extras (--all).
EXTRA_TOTAL=0
EXTRA_PASSED=0
EXTRA_SKIPPED=0
EXTRA_FAILED=0

run_extra() {
    local name="$1"
    shift
    local log="$TMP_DIR/extra_${name}.log"
    local rc

    EXTRA_TOTAL=$((EXTRA_TOTAL + 1))
    if command -v timeout >/dev/null 2>&1; then
        timeout -k 5 "$EXTRA_TIMEOUT" "$@" >"$log" 2>&1
    else
        "$@" >"$log" 2>&1
    fi
    rc=$?
    cat "$log"
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo "[FAIL] run_all.extra.$name: timed out after ${EXTRA_TIMEOUT}s"
        EXTRA_FAILED=$((EXTRA_FAILED + 1))
        return 1
    fi
    if [ "$rc" -ne 0 ] || grep -q '^\[FAIL\]' "$log"; then
        echo "[FAIL] run_all.extra.$name: failed (rc=$rc)"
        EXTRA_FAILED=$((EXTRA_FAILED + 1))
        return 1
    fi
    if ! grep -qE '^\[(PASS|SKIP)\]' "$log"; then
        echo "[FAIL] run_all.extra.$name: no PASS/SKIP marker (rc=$rc)"
        EXTRA_FAILED=$((EXTRA_FAILED + 1))
        return 1
    fi
    if grep -q '^\[SKIP\]' "$log" && ! grep -q '^\[PASS\]' "$log"; then
        echo "[INFO] run_all.extra.$name: SKIP"
        EXTRA_SKIPPED=$((EXTRA_SKIPPED + 1))
        return 0
    fi
    echo "[PASS] run_all.extra.$name"
    EXTRA_PASSED=$((EXTRA_PASSED + 1))
    return 0
}

if [ "$ALL_MODE" -eq 1 ] && [ "$COMPILE_ONLY" -eq 0 ]; then
    echo
    echo "=== Final acceptance extras (--all) ==="

    # 1. NBL migration compat layer (per selected mode, interposer-safe).
    if [ -x "$REPO_ROOT/tests/compat/test_nbl_shim_swap.sh" ]; then
        for dm in "${MODES[@]}"; do
            if [ -n "$dm" ]; then
                run_extra "compat.dyn${dm}" \
                    env "LD_PRELOAD=$INTERPOSER_SO" \
                    "WEFT_RUN_ALL_FORCE_DYNAREC=$dm" \
                    "WEFT_RUN_ALL_LIBWEFT=$WEFT_BUILD_DIR/libweft.so" \
                    "$REPO_ROOT/tests/compat/test_nbl_shim_swap.sh"
            else
                run_extra "compat" "$REPO_ROOT/tests/compat/test_nbl_shim_swap.sh"
            fi
        done
    else
        echo "[FAIL] run_all.extra.compat: missing tests/compat/test_nbl_shim_swap.sh"
        EXTRA_TOTAL=$((EXTRA_TOTAL + 1))
        EXTRA_FAILED=$((EXTRA_FAILED + 1))
    fi

    # 2. Real browser engine smoke (and optional 30s Xvfb soak).
    if [ -x "$REPO_ROOT/tests/real/run_browser_engine.sh" ]; then
        real_args=(--smoke)
        if [ "$DYNAREC_MODE" = "0" ] || [ "$DYNAREC_MODE" = "1" ]; then
            real_args+=(--dynarec "$DYNAREC_MODE")
        fi
        run_extra "real.smoke" "$REPO_ROOT/tests/real/run_browser_engine.sh" "${real_args[@]}"
        if [ "$WITH_SOAK" -eq 1 ]; then
            soak_args=(--soak --duration "$SOAK_DURATION")
            if [ "$DYNAREC_MODE" = "0" ] || [ "$DYNAREC_MODE" = "1" ]; then
                soak_args+=(--dynarec "$DYNAREC_MODE")
            fi
            run_extra "real.soak" "$REPO_ROOT/tests/real/run_browser_engine.sh" "${soak_args[@]}"
        else
            echo "[INFO] run_all: real soak not requested (use --with-soak for --soak --duration ${SOAK_DURATION})"
        fi
    else
        echo "[FAIL] run_all.extra.real.smoke: missing tests/real/run_browser_engine.sh"
        EXTRA_TOTAL=$((EXTRA_TOTAL + 1))
        EXTRA_FAILED=$((EXTRA_FAILED + 1))
    fi

    # 3. Performance / 100-cycle stability benchmark (skip repeated suites).
    if [ -x "$REPO_ROOT/tests/perf/bench_calls.sh" ]; then
        perf_args=(--skip-suites --no-real-engine)
        if [ "$DYNAREC_MODE" = "0" ] || [ "$DYNAREC_MODE" = "1" ]; then
            perf_args+=(--dynarec "$DYNAREC_MODE")
            perf_out="$WEFT_BUILD_DIR/acceptance/perf_dyn${DYNAREC_MODE}"
        else
            perf_out="$WEFT_BUILD_DIR/acceptance/perf"
        fi
        perf_args+=(--out "$perf_out")
        run_extra "perf" "$REPO_ROOT/tests/perf/bench_calls.sh" "${perf_args[@]}"
    else
        echo "[FAIL] run_all.extra.perf: missing tests/perf/bench_calls.sh"
        EXTRA_TOTAL=$((EXTRA_TOTAL + 1))
        EXTRA_FAILED=$((EXTRA_FAILED + 1))
    fi

    # 4. Packaging verification (requires existing build artifacts).
    if [ ! -x "$REPO_ROOT/packaging/verify_package.sh" ]; then
        echo "[FAIL] run_all.extra.packaging.verify: missing packaging/verify_package.sh"
        EXTRA_TOTAL=$((EXTRA_TOTAL + 1))
        EXTRA_FAILED=$((EXTRA_FAILED + 1))
    elif [ ! -s "$WEFT_BUILD_DIR/libweft.so" ] || \
         [ ! -s "$WEFT_BUILD_DIR/libweft-engine.so" ]; then
        echo "[SKIP] run_all.extra.packaging.verify: missing build/libweft.so or libweft-engine.so"
        EXTRA_TOTAL=$((EXTRA_TOTAL + 1))
        EXTRA_SKIPPED=$((EXTRA_SKIPPED + 1))
    else
        run_extra "packaging.verify" "$REPO_ROOT/packaging/verify_package.sh"
    fi

    # 5. Legacy exit red-evidence check (must reuse existing baseline, never
    # rebuild box64/libbox64).
    LEGACY_REPRO="$REPO_ROOT/tests/initial/suites/exit_legacy/repro.sh"
    if [ ! -x "$LEGACY_REPRO" ]; then
        echo "[FAIL] run_all.extra.legacy.exit_red: missing $LEGACY_REPRO"
        EXTRA_TOTAL=$((EXTRA_TOTAL + 1))
        EXTRA_FAILED=$((EXTRA_FAILED + 1))
    elif [ ! -s "$WEFT_BUILD_DIR/box64/libbox64.so" ]; then
        echo "[SKIP] run_all.extra.legacy.exit_red: legacy baseline $WEFT_BUILD_DIR/box64/libbox64.so missing; not rebuilding box64"
        EXTRA_TOTAL=$((EXTRA_TOTAL + 1))
        EXTRA_SKIPPED=$((EXTRA_SKIPPED + 1))
    else
        run_extra "legacy.exit_red" "$LEGACY_REPRO"
    fi

    echo "Extras summary: $EXTRA_PASSED passed, $EXTRA_SKIPPED skipped, $EXTRA_FAILED failed (total $EXTRA_TOTAL)"
fi

if [ "$ALL_MODE" -eq 1 ] && [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[INFO] run_all: --all extra checks skipped in --compile-only mode"
fi

if [ "$FAILED" -ne 0 ]; then
    echo "Failed suites: ${FAILED_NAMES[*]}"
fi
if [ "$FAILED" -ne 0 ] || [ "$EXTRA_FAILED" -ne 0 ]; then
    exit 1
fi
exit 0
