#!/usr/bin/env bash
# Reproducible ASan+UBSan / TSan build and run entry for Weft test/tool targets.
#
# Usage:
#   tests/sanitizer/run_sanitizers.sh [options] [kind ...]
#
# Options:
#   --stress          Run tests/stress/**/stress_*.c fixtures instead of the
#                     clean minimal smoke fixture. Fixtures that cannot run on
#                     the selected sanitizer/host print an explicit [SKIP] and
#                     exit 77; rc=77 is counted as skipped (not PASS).
#   --rebuild         Force CMake configure for the selected build dir(s).
#   --build-root DIR  Base directory for per-kind build trees
#                     (default: <repo>/build-sanitizer).
#   --plain           Configure with sanitizers disabled (WEFT_SANITIZER=OFF)
#                     to run the same stress/smoke targets in an ordinary build.
#   -h, --help        Show this help.
#
# Kinds: asan-ubsan, tsan, all (default: all).
# Environment:
#   CC                Host C compiler used to configure CMake (default: cc)
#   WEFT_SANITIZER_BUILD_ROOT  Same as --build-root
#   WEFT_STRESS_ITERS Forwarded to stress fixtures.
#
# Build directories default to:
#   <build-root>/asan-ubsan and <build-root>/tsan (or <build-root>/plain).
# Sanitizer flags are applied only to the sanitized test core copy and
# sanitizer/stress test binaries; libweft.so / weft_core remain unsanitized.

set -u

LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
CC_BIN="${CC:-cc}"

STRESS=0
REBUILD=0
PLAIN=0
BUILD_ROOT="${WEFT_SANITIZER_BUILD_ROOT:-$REPO_ROOT/build-sanitizer}"
KINDS=()

usage() {
    awk 'NR == 1 { next } /^#/ { sub(/^# ?/, ""); print; next } { exit }' "$0"
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --stress) STRESS=1 ;;
        --rebuild) REBUILD=1 ;;
        --plain) PLAIN=1 ;;
        --build-root)
            BUILD_ROOT="${2:-}"
            shift
            ;;
        --build-root=*)
            BUILD_ROOT="${1#--build-root=}"
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        asan-ubsan|tsan|all)
            KINDS+=("$1")
            ;;
        *)
            echo "[FAIL] sanitizer: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

if [ "${#KINDS[@]}" -eq 0 ]; then
    KINDS=(all)
fi
case "$BUILD_ROOT" in
    ""|/*) ;;
    *) BUILD_ROOT="$PWD/$BUILD_ROOT" ;;
esac

TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/weft-sanitizer.XXXXXX")" || {
    echo "[FAIL] sanitizer.setup: mktemp failed under ${TMPDIR:-/tmp}" >&2
    exit 1
}
cleanup() {
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT INT TERM

if ! command -v cmake >/dev/null 2>&1; then
    echo "[FAIL] sanitizer.setup: cmake not found" >&2
    exit 1
fi
if ! command -v "$CC_BIN" >/dev/null 2>&1; then
    echo "[FAIL] sanitizer.setup: host C compiler not found: $CC_BIN" >&2
    exit 1
fi

probe_sanitizer() {
    local kind="$1"
    local flags
    case "$kind" in
        asan-ubsan) flags="-fsanitize=address,undefined" ;;
        tsan) flags="-fsanitize=thread" ;;
        plain) return 0 ;;
        *) return 1 ;;
    esac
    local src="$TMP_ROOT/probe_$kind.c"
    local bin="$TMP_ROOT/probe_$kind"
    cat >"$src" <<'PROBE'
#include <pthread.h>
static void *fn(void *p) { (void)p; return 0; }
int main(void) { pthread_t t; if (pthread_create(&t, 0, fn, 0) != 0) return 2; pthread_join(t, 0); return 0; }
PROBE
    if ! "$CC_BIN" -O1 -g $flags "$src" -pthread -o "$bin" >"$TMP_ROOT/probe_$kind.log" 2>&1; then
        echo "[SKIP] sanitizer.$kind: host compiler $CC_BIN cannot compile/link $flags (see alternative: run unit tests with sanitizer flags or an instrumented host toolchain)" >&2
        sed 's/^/  /' "$TMP_ROOT/probe_$kind.log" >&2
        return 1
    fi
    if ! timeout -k 5 15 "$bin" >"$TMP_ROOT/probe_$kind.run" 2>&1; then
        echo "[SKIP] sanitizer.$kind: sanitizer runtime probe failed on this host" >&2
        sed 's/^/  /' "$TMP_ROOT/probe_$kind.run" >&2
        return 1
    fi
    return 0
}

sanitizer_env() {
    local kind="$1"
    case "$kind" in
        asan-ubsan)
            printf '%s\n' \
                "ASAN_OPTIONS=abort_on_error=1:detect_leaks=1:strict_string_checks=1" \
                "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1"
            ;;
        tsan)
            printf '%s\n' \
                "TSAN_OPTIONS=halt_on_error=1:report_signal_unsafe=0"
            ;;
        plain) ;;
    esac
}

discover_targets() {
    local build_dir="$1" pattern="$2"
    cmake --build "$build_dir" --target help 2>/dev/null \
        | sed -n 's/^\.\.\. \([^ ]*\).*/\1/p' \
        | grep -E "$pattern" || true
}

run_one_binary() {
    local kind="$1" build_dir="$2" target="$3" log
    log="$TMP_ROOT/${kind}_${target}.log"
    local bin="$build_dir/tests/sanitizer/$target"
    if [ ! -x "$bin" ]; then
        echo "[FAIL] sanitizer.$kind.$target: binary missing: $bin"
        return 1
    fi
    local -a env_args=()
    local line
    while IFS= read -r line; do
        [ -n "$line" ] && env_args+=("$line")
    done < <(sanitizer_env "$kind")
    timeout -k 5 120 env "${env_args[@]}" "$bin" >"$log" 2>&1
    local rc=$?
    cat "$log"
    if [ "$rc" -eq 0 ]; then
        echo "[PASS] sanitizer.$kind.$target"
        return 0
    fi
    if [ "$rc" -eq 77 ]; then
        echo "[SKIP] sanitizer.$kind.$target: fixture reported platform/environment SKIP (rc=77; not counted as PASS)"
        return 77
    fi
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
        echo "[FAIL] sanitizer.$kind.$target: timed out after 120s"
    else
        echo "[FAIL] sanitizer.$kind.$target: exited rc=$rc (sanitizer/assertion failure)"
    fi
    return 1
}

FAILED=0
PASSED=0
SKIPPED=0
for requested in "${KINDS[@]}"; do
    if [ "$PLAIN" -eq 1 ]; then
        current_kinds=("plain")
    elif [ "$requested" = "all" ]; then
        current_kinds=("asan-ubsan" "tsan")
    else
        current_kinds=("$requested")
    fi
    for kind in "${current_kinds[@]}"; do
        mode_kind="$kind"
        if [ "$mode_kind" = "plain" ]; then
            BUILD_DIR="$BUILD_ROOT/plain"
            SAN_OPT="OFF"
        else
            BUILD_DIR="$BUILD_ROOT/$mode_kind"
            SAN_OPT="$mode_kind"
        fi

        if [ "$mode_kind" != "plain" ]; then
            if ! probe_sanitizer "$mode_kind"; then
                FAILED=$((FAILED + 1))
                continue
            fi
        fi

        if [ "$REBUILD" -eq 1 ] || [ ! -f "$BUILD_DIR/CMakeCache.txt" ]; then
            echo "[INFO] sanitizer.$mode_kind: configuring $BUILD_DIR (WEFT_SANITIZER=$SAN_OPT)"
            if ! cmake -S "$REPO_ROOT" -B "$BUILD_DIR" \
                -DCMAKE_BUILD_TYPE=RelWithDebInfo \
                "-DWEFT_SANITIZER=$SAN_OPT" \
                "-DCMAKE_C_COMPILER=$CC_BIN" \
                >"$TMP_ROOT/configure_$mode_kind.log" 2>&1; then
                cat "$TMP_ROOT/configure_$mode_kind.log"
                echo "[FAIL] sanitizer.$mode_kind: cmake configure failed"
                FAILED=$((FAILED + 1))
                continue
            fi
        fi

        if [ "$STRESS" -eq 1 ]; then
            mapfile -t targets < <(discover_targets "$BUILD_DIR" '^stress_')
            if [ "${#targets[@]}" -eq 0 ]; then
                echo "[FAIL] sanitizer.$mode_kind: no stress_* targets discovered"
                FAILED=$((FAILED + 1))
                continue
            fi
        else
            mapfile -t targets < <(discover_targets "$BUILD_DIR" '^weft_sanitizer_smoke_')
            if [ "${#targets[@]}" -eq 0 ]; then
                echo "[FAIL] sanitizer.$mode_kind: no weft_sanitizer_* targets discovered"
                FAILED=$((FAILED + 1))
                continue
            fi
        fi

        for target in "${targets[@]}"; do
            echo "[INFO] sanitizer.$mode_kind: building $target"
            if ! cmake --build "$BUILD_DIR" --target "$target" -j \
                >"$TMP_ROOT/build_${mode_kind}_${target}.log" 2>&1; then
                cat "$TMP_ROOT/build_${mode_kind}_${target}.log"
                echo "[FAIL] sanitizer.$mode_kind.$target: build failed"
                FAILED=$((FAILED + 1))
                continue
            fi
            run_rc=0
            run_one_binary "$mode_kind" "$BUILD_DIR" "$target" || run_rc=$?
            if [ "$run_rc" -eq 0 ]; then
                PASSED=$((PASSED + 1))
            elif [ "$run_rc" -eq 77 ]; then
                SKIPPED=$((SKIPPED + 1))
            else
                FAILED=$((FAILED + 1))
            fi
        done
    done
done

if [ "$FAILED" -ne 0 ]; then
    echo "sanitizer summary: passed=$PASSED skipped=$SKIPPED failed=$FAILED"
    exit 1
fi
echo "sanitizer summary: passed=$PASSED skipped=$SKIPPED failed=0"
exit 0
