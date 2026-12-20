#!/usr/bin/env bash
# Legacy exit() baseline crash reproducer (task 2.5, TDD red).
#
# Runs an x86_64 guest under the unmodified box64 libbox64 baseline with
# multiple host worker threads executing guest code while one thread calls
# guest exit(42). On the baseline, my_exit() invokes endBox64() global teardown
# while workers are still executing; workers hit SIGSEGV in guest code/context
# and box64's signal handler often hides it with _exit(box64_exit_code),
# yielding exit code 42 plus "Sigfault/Segbus while quitting, exiting silently"
# in the log (or a visible signal/timeout).
#
# Success semantics:
#   - Default: return 0 only when a defect attempt is reproduced with one of
#     the exact expected legacy-baseline outcomes:
#       * crash: SIGSEGV (shell rc 139) or SIGBUS (shell rc 135);
#       * hidden-crash: exit code 42 accompanied by the box64
#         "Sigfault/Segbus while quitting" marker;
#       * timeout: rc 124/137 after the runner reached guest_exit(42)
#         (SIGALRM/external timeout while workers race teardown).
#     Clean exit 42, rc 7 ("guest_exit returned"), unexpected signals, or any
#     other non-42 exit (e.g. harness/usage error) are NOT reproduced.
#     Return non-zero unless every attempt is clean/unexpected (not reproduced).
#   - --no-crash: observation mode, single attempt. It never prints [PASS].
#     If crash evidence is observed it prints [OBS] and returns 0; if no crash
#     is observed it prints [FAIL] and returns non-zero (no false PASS).
#
# Usage:
#   repro.sh [--no-crash] [--attempts N] [--threads N] [--iters N]
#            [--timeout SEC] [--force-build]
#
# Environment:
#   WEFT_BUILD_DIR       repo build dir (default: <repo>/build)
#   WEFT_BOX64_BUILD_DIR box64 build dir (default: $WEFT_BUILD_DIR/box64)
#   BOX64_LOG            default 1 in this script (needed to observe hidden
#                        worker SIGSEGV); BOX64_DYNAREC is left to box64 default.

set -u

LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
WEFT_BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
BOX64_BUILD="${WEFT_BOX64_BUILD_DIR:-$WEFT_BUILD_DIR/box64}"
OUT_DIR="${WEFT_EXIT_LEGACY_OUT:-$REPO_ROOT/build/exit_legacy}"
CC_BIN="${CC:-cc}"

ATTEMPTS=8
THREADS=6
ITERS=2000000
TIMEOUT_SEC=5
NO_CRASH=0
FORCE_BUILD=0

usage() {
    sed -n '2,38p' "$0" | sed 's/^# \{0,1\}//'
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --no-crash)
            NO_CRASH=1
            ;;
        --attempts)
            shift
            [ "$#" -gt 0 ] || { echo "[FAIL] repro: --attempts needs a value" >&2; exit 2; }
            ATTEMPTS="$1"
            ;;
        --threads)
            shift
            [ "$#" -gt 0 ] || { echo "[FAIL] repro: --threads needs a value" >&2; exit 2; }
            THREADS="$1"
            ;;
        --iters)
            shift
            [ "$#" -gt 0 ] || { echo "[FAIL] repro: --iters needs a value" >&2; exit 2; }
            ITERS="$1"
            ;;
        --timeout)
            shift
            [ "$#" -gt 0 ] || { echo "[FAIL] repro: --timeout needs a value" >&2; exit 2; }
            TIMEOUT_SEC="$1"
            ;;
        --force-build)
            FORCE_BUILD=1
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[FAIL] repro: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

case "$ATTEMPTS" in ''|*[!0-9]*|0) echo "[FAIL] repro: invalid --attempts: $ATTEMPTS" >&2; exit 2;; esac
case "$THREADS" in ''|*[!0-9]*) echo "[FAIL] repro: invalid --threads: $THREADS" >&2; exit 2;; esac
if [ "$THREADS" -lt 1 ] || [ "$THREADS" -gt 32 ]; then
    echo "[FAIL] repro: --threads must be 1..32" >&2
    exit 2
fi
case "$ITERS" in ''|*[!0-9]*|0) echo "[FAIL] repro: invalid --iters: $ITERS" >&2; exit 2;; esac
case "$TIMEOUT_SEC" in ''|*[!0-9]*|0) echo "[FAIL] repro: invalid --timeout: $TIMEOUT_SEC" >&2; exit 2;; esac

mkdir -p "$OUT_DIR" || exit 1
WORK_DIR="$(mktemp -d "$OUT_DIR/work.XXXXXX")" || {
    echo "[FAIL] repro.setup: mktemp failed under $OUT_DIR" >&2
    exit 1
}
cleanup() {
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT INT TERM

# 1. Ensure legacy baseline libbox64.so is built/reused.
BUILD_ARGS=()
if [ "$FORCE_BUILD" -eq 1 ]; then
    BUILD_ARGS+=(--force)
fi
if ! WEFT_BOX64_BUILD_DIR="$BOX64_BUILD" \
    "$REPO_ROOT/tests/baseline/build_legacy.sh" "${BUILD_ARGS[@]}"; then
    echo "[FAIL] repro: legacy baseline build failed" >&2
    exit 1
fi

# 2. Build guest x86_64 library.
GUEST_SO="$WORK_DIR/libguest_exit_stress.so"
if ! "$INITIAL_DIR/build_guest.sh" \
    "$SCRIPT_DIR/guest_exit_stress.c" "$GUEST_SO"; then
    echo "[FAIL] repro: failed to compile guest_exit_stress.c" >&2
    exit 1
fi

# 3. Build host runner against legacy libbox64.
RUNNER="$WORK_DIR/runner_exit_legacy"
if ! "$CC_BIN" -std=c11 -O2 -Wall -Wextra \
    -I"$REPO_ROOT/third_party/box64/libbox64/include" \
    -I"$INITIAL_DIR" \
    "$SCRIPT_DIR/runner_exit_legacy.c" \
    -L"$BOX64_BUILD" -lbox64 -Wl,-rpath,"$BOX64_BUILD" -lpthread \
    -o "$RUNNER"; then
    echo "[FAIL] repro: failed to compile/link host runner against legacy libbox64" >&2
    exit 1
fi

effective_log="${BOX64_LOG:-1}"
TIMEOUT_BIN=""
if command -v timeout >/dev/null 2>&1; then
    TIMEOUT_BIN="timeout"
fi

# Run one attempt; sets ATTEMPT_RC, ATTEMPT_LOG, ATTEMPT_KIND, ATTEMPT_DETAIL.
# ATTEMPT_KIND values: setup-fail, crash, hidden-crash, timeout, normal-42, other-non42, no-exit-return.
run_attempt() {
    local idx="$1"
    local log="$OUT_DIR/attempt_${idx}.log"
    local ext_timeout=$((TIMEOUT_SEC + 3))
    local rc

    ATTEMPT_LOG="$log"
    ATTEMPT_RC=0
    ATTEMPT_KIND=""
    ATTEMPT_DETAIL=""

    if [ -n "$TIMEOUT_BIN" ]; then
        BOX64_LOG="$effective_log" \
            timeout -k 2 "$ext_timeout" \
            "$RUNNER" "$GUEST_SO" "$THREADS" "$ITERS" "$TIMEOUT_SEC" \
            >"$log" 2>&1
        rc=$?
    else
        BOX64_LOG="$effective_log" \
            "$RUNNER" "$GUEST_SO" "$THREADS" "$ITERS" "$TIMEOUT_SEC" \
            >"$log" 2>&1
        rc=$?
    fi
    ATTEMPT_RC="$rc"

    if grep -q '^\[FAIL\] exit_legacy\.setup:' "$log"; then
        ATTEMPT_KIND="setup-fail"
        ATTEMPT_DETAIL="$(grep -m1 '^\[FAIL\] exit_legacy\.setup:' "$log")"
        return 0
    fi
    if ! grep -q '^\[OBS\] exit_legacy: .*calling guest_exit(42)' "$log"; then
        ATTEMPT_KIND="setup-fail"
        ATTEMPT_DETAIL="host runner did not reach guest_exit call (rc=$rc)"
        return 0
    fi

    local hidden=0
    if grep -q 'Sigfault/Segbus while quitting' "$log"; then
        hidden=1
    fi

    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        if grep -q '^\[TIMEOUT\]' "$log"; then
            ATTEMPT_KIND="timeout"
            ATTEMPT_DETAIL="runner alarm timeout after ${TIMEOUT_SEC}s while guest_exit(42) was terminating"
        elif [ "$rc" -eq 137 ]; then
            ATTEMPT_KIND="timeout"
            ATTEMPT_DETAIL="external timeout SIGKILL after ${ext_timeout}s while guest_exit(42) was terminating"
        else
            ATTEMPT_KIND="timeout"
            ATTEMPT_DETAIL="external timeout after ${ext_timeout}s while guest_exit(42) was terminating"
        fi
    elif [ "$rc" -eq 42 ] && [ "$hidden" -eq 1 ]; then
        ATTEMPT_KIND="hidden-crash"
        local count
        count="$(grep -c 'Sigfault/Segbus while quitting' "$log" || true)"
        ATTEMPT_DETAIL="exit code 42 but $count worker SIGSEGV/SIGBUS marker(s) 'Sigfault/Segbus while quitting, exiting silently'"
    elif [ "$rc" -eq 42 ]; then
        ATTEMPT_KIND="normal-42"
        ATTEMPT_DETAIL="clean exit code 42 (no crash evidence)"
    elif [ "$rc" -eq 139 ] || [ "$rc" -eq 135 ]; then
        local sig=$((rc - 128))
        ATTEMPT_KIND="crash"
        if [ "$sig" -eq 11 ]; then
            ATTEMPT_DETAIL="terminated by SIGSEGV (shell rc=$rc)"
        else
            ATTEMPT_DETAIL="terminated by SIGBUS (shell rc=$rc)"
        fi
    elif [ "$rc" -eq 7 ]; then
        ATTEMPT_KIND="unexpected-return"
        ATTEMPT_DETAIL="guest_exit returned without terminating process (rc=7, not baseline crash evidence)"
    elif [ "$rc" -gt 128 ]; then
        local sig=$((rc - 128))
        ATTEMPT_KIND="unexpected-signal"
        ATTEMPT_DETAIL="terminated by unexpected signal $sig (shell rc=$rc; expected SIGSEGV/SIGBUS)"
    else
        ATTEMPT_KIND="other-non42"
        ATTEMPT_DETAIL="unexpected exit code $rc (not 42; not baseline crash evidence)"
    fi
    return 0
}

is_reproduced_kind() {
    case "$1" in
        crash|hidden-crash|timeout) return 0 ;;
        *) return 1 ;;
    esac
}

print_evidence() {
    local log="$1"
    echo "[OBS] evidence excerpt from $log:"
    grep -nE '^\[OBS\]|^\[TIMEOUT\]|Sigfault/Segbus|Calling exit\(' "$log" | head -n 12 | sed 's/^/  /' || true
}

if [ "$NO_CRASH" -eq 1 ]; then
    # Observation-only mode: one attempt, never emits [PASS].
    echo "[OBS] repro --no-crash: running single observation attempt (threads=$THREADS iters=$ITERS timeout=${TIMEOUT_SEC}s)"
    run_attempt 1
    if [ "$ATTEMPT_KIND" = "setup-fail" ]; then
        echo "[FAIL] repro: setup failure: $ATTEMPT_DETAIL" >&2
        cat "$ATTEMPT_LOG" >&2
        exit 1
    fi
    print_evidence "$ATTEMPT_LOG"
    if is_reproduced_kind "$ATTEMPT_KIND"; then
        echo "[OBS] repro --no-crash: observed baseline defect: $ATTEMPT_KIND ($ATTEMPT_DETAIL)"
        echo "[OBS] repro --no-crash: observation only, no [PASS] verdict emitted"
        exit 0
    fi
    echo "[FAIL] repro --no-crash: no baseline crash evidence observed: $ATTEMPT_KIND ($ATTEMPT_DETAIL)"
    exit 1
fi

echo "[OBS] exit_legacy repro: threads=$THREADS iters=$ITERS timeout=${TIMEOUT_SEC}s attempts=$ATTEMPTS BOX64_LOG=$effective_log"
for attempt in $(seq 1 "$ATTEMPTS"); do
    run_attempt "$attempt"
    echo "[OBS] attempt $attempt/$ATTEMPTS: rc=$ATTEMPT_RC kind=$ATTEMPT_KIND ($ATTEMPT_DETAIL) log=$ATTEMPT_LOG"

    if [ "$ATTEMPT_KIND" = "setup-fail" ]; then
        echo "[FAIL] repro: harness/setup failure on attempt $attempt: $ATTEMPT_DETAIL" >&2
        cat "$ATTEMPT_LOG" >&2
        exit 1
    fi

    if is_reproduced_kind "$ATTEMPT_KIND"; then
        print_evidence "$ATTEMPT_LOG"
        cp "$ATTEMPT_LOG" "$OUT_DIR/repro_sample.log"
        echo "[PASS] exit_legacy.reproduced: attempt=$attempt rc=$ATTEMPT_RC kind=$ATTEMPT_KIND ($ATTEMPT_DETAIL)"
        echo "[PASS] exit_legacy.reproduced: sample_log=$OUT_DIR/repro_sample.log"
        exit 0
    fi
done

echo "[FAIL] exit_legacy.not_reproduced: all $ATTEMPTS attempt(s) lacked the exact expected SIGSEGV/SIGBUS or hidden-crash/timeout evidence (clean 42 or unexpected exit); strengthen pressure or inspect logs"
exit 1
