#!/usr/bin/env bash
# Real libbrowserengine-x86_64.so integration smoke / soak (task 7.2).
#
# Usage:
#   tests/real/run_browser_engine.sh --smoke [options]
#   tests/real/run_browser_engine.sh --soak  [options]
#   tests/real/run_browser_engine.sh --compile
#
# Options:
#   --smoke          Load real engine via libweft public API and check version,
#                    get_param_by_id/free 1000x and global_init callbacks with
#                    weft_config.dynarec=0 and dynarec=1.
#   --soak, --xvfb   Build a temporary app stage (symlinks only, never copying
#                    NBL binaries) with libbrowserengine.so rebuilt from the
#                    reference generated shim + compat/weft_nbl_runtime.c, run
#                    the Electron app under Xvfb with dynarec=0 and 1, watch for
#                    SIGSEGV/be-server/sockets and clean up.
#   --compile        Build the host smoke runner only (and syntax-check it).
#   --no-fork        Run smoke cases in the parent process (debugging).
#   --dynarec N      Restrict smoke/soak to dynarec 0 or 1 (default both).
#   --duration SEC   Soak runtime per dynarec mode (default 30).
#   --timeout SEC    Hard timeout per smoke runner invocation (default 120).
#   --soak-home DIR  Use DIR as HOME for the soak app (e.g. a copy of an
#                    auto-login HOME); otherwise a fresh temp HOME is used.
#
# Environment:
#   WEFT_BUILD_DIR        build dir containing libweft.so (default <repo>/build)
#   REAL_ENGINE_LIB       real engine path (default /opt/baidunetdisk/libbrowserengine-x86_64.so)
#   WEFT_NBL_SHIM_SRC     reference generated shim source (read-only)
#   CC                    host C compiler (default cc)
#
# The script never modifies host LD_LIBRARY_PATH/BOX64_* variables, system
# libraries, /opt/baidunetdisk, or third_party/box64.

set -u

LC_ALL=C
export LC_ALL

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
CC_BIN="${CC:-cc}"
REAL_LIB="${REAL_ENGINE_LIB:-/opt/baidunetdisk/libbrowserengine-x86_64.so}"
APP_DIR="/opt/baidunetdisk"
WEFT_BRIDGE_DIR="${WEFT_BRIDGE_DIR:-/home/wgq/workspace/loong-apps/scripts/baidunetdisk-8.11.2/weft-bridge}"
NBL_SHIM_SRC="${WEFT_NBL_SHIM_SRC:-$WEFT_BRIDGE_DIR/generated/weft_shim.c}"
WEFT_RUNTIME_SRC="${WEFT_RUNTIME_SRC:-$WEFT_BRIDGE_DIR/runtime/weft_runtime.c}"

MODE=""
COMPILE_ONLY=0
NO_FORK=0
DYNAREC_FILTER=""
SOAK_DURATION=30
SMOKE_TIMEOUT=120
SOAK_HOME=""

usage() {
    sed -n '2,33p' "$0" | sed 's/^# \{0,1\}//'
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --smoke)
            MODE="smoke"
            ;;
        --soak|--xvfb)
            MODE="soak"
            ;;
        --compile)
            COMPILE_ONLY=1
            ;;
        --no-fork)
            NO_FORK=1
            ;;
        --dynarec)
            DYNAREC_FILTER="${2:-}"
            shift
            ;;
        --dynarec=*)
            DYNAREC_FILTER="${1#--dynarec=}"
            ;;
        --duration)
            SOAK_DURATION="${2:-}"
            shift
            ;;
        --timeout)
            SMOKE_TIMEOUT="${2:-}"
            shift
            ;;
        --soak-home)
            SOAK_HOME="${2:-}"
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[FAIL] real: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

if [ -z "$MODE" ]; then
    MODE="smoke"
fi
if [ -n "$DYNAREC_FILTER" ] && [ "$DYNAREC_FILTER" != "0" ] &&
   [ "$DYNAREC_FILTER" != "1" ]; then
    echo "[FAIL] real: invalid --dynarec '$DYNAREC_FILTER' (expected 0 or 1)" >&2
    exit 2
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-real.XXXXXX")" || {
    echo "[FAIL] real: mktemp failed"
    exit 1
}
APP_PID=""
XVFB_PID=""
cleanup() {
    if [ -n "$APP_PID" ]; then
        kill -TERM "$APP_PID" 2>/dev/null || true
        sleep 0.5
        kill -KILL "$APP_PID" 2>/dev/null || true
        wait "$APP_PID" 2>/dev/null || true
    fi
    if [ -n "$XVFB_PID" ]; then
        kill -TERM "$XVFB_PID" 2>/dev/null || true
        wait "$XVFB_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

if [ ! -e "$REAL_LIB" ]; then
    echo "[SKIP] real: real engine library not found: $REAL_LIB"
    echo "[SKIP] real: reason: /opt/baidunetdisk/libbrowserengine-x86_64.so is required for real-engine integration smoke/soak"
    echo "[SKIP] real.browser_engine"
    exit 0
fi
if [ ! -r "$REAL_LIB" ]; then
    echo "[SKIP] real: real engine library is not readable: $REAL_LIB"
    echo "[SKIP] real.browser_engine"
    exit 0
fi

RUNNER="$TMP_DIR/runner_browser_engine"
build_runner() {
    if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 \
        -I"$REPO_ROOT/include" \
        -c "$SCRIPT_DIR/runner_browser_engine.c" -o "$TMP_DIR/runner.o"; then
        echo "[FAIL] real.compile: host runner syntax check failed"
        return 1
    fi
    if [ "$COMPILE_ONLY" -eq 1 ] && [ ! -s "$BUILD_DIR/libweft.so" ]; then
        return 0
    fi
    if [ ! -s "$BUILD_DIR/libweft.so" ]; then
        echo "[FAIL] real.build: missing $BUILD_DIR/libweft.so"
        return 1
    fi
    if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 \
        -I"$REPO_ROOT/include" \
        "$SCRIPT_DIR/runner_browser_engine.c" \
        -L"$BUILD_DIR" -Wl,-rpath,"$BUILD_DIR" -Wl,--no-as-needed \
        -lweft -ldl -lpthread \
        -o "$RUNNER"; then
        echo "[FAIL] real.compile: failed to link host runner against libweft.so"
        return 1
    fi
    return 0
}

if ! build_runner; then
    exit 1
fi
if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] real.compile"
    exit 0
fi

if [ ! -s "$BUILD_DIR/libweft.so" ]; then
    echo "[FAIL] real.build: missing $BUILD_DIR/libweft.so"
    exit 1
fi
if [ ! -s "$BUILD_DIR/libweft-engine.so" ]; then
    echo "[FAIL] real.build: missing $BUILD_DIR/libweft-engine.so"
    exit 1
fi

dynarec_modes() {
    if [ -n "$DYNAREC_FILTER" ]; then
        printf '%s\n' "$DYNAREC_FILTER"
    else
        printf '0\n1\n'
    fi
}

run_smoke() {
    local d rc
    local env_args=()
    if [ "$NO_FORK" -eq 1 ]; then
        env_args+=(--no-fork)
    fi
    mkdir -p "$TMP_DIR/home"
    echo "[INFO] real: engine=$REAL_LIB"
    echo "[INFO] real: build=$BUILD_DIR/libweft.so (+libweft-engine.so)"
    echo "[INFO] real: version=$(file -b "$REAL_LIB" | cut -d, -f1-2)"
    echo "[INFO] real: HOME=$TMP_DIR/home (isolated temp HOME)"
    for d in $(dynarec_modes); do
        echo "[INFO] real: running smoke with weft_config.dynarec=$d"
        (
            cd "$TMP_DIR" || exit 1
            env HOME="$TMP_DIR/home" \
                XDG_CONFIG_HOME="$TMP_DIR/home/.config" \
                XDG_CACHE_HOME="$TMP_DIR/home/.cache" \
                timeout -k 5 "$SMOKE_TIMEOUT" \
                "$RUNNER" --dynarec "$d" "${env_args[@]}"
        )
        rc=$?
        if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
            echo "[FAIL] real.smoke.dyn$d: timed out after ${SMOKE_TIMEOUT}s"
            return 1
        fi
        if [ "$rc" -ne 0 ]; then
            echo "[FAIL] real.smoke.dyn$d: runner failed with exit code $rc"
            return "$rc"
        fi
    done
    echo "[PASS] real.browser_engine_smoke"
    return 0
}

run_soak() {
    local app_bin="$APP_DIR/baidunetdisk"
    local stage="$TMP_DIR/stage"
    local d rc
    local missing=""

    if [ ! -x "$app_bin" ]; then
        missing="missing $app_bin"
    elif ! command -v Xvfb >/dev/null 2>&1; then
        missing="Xvfb not installed"
    elif [ ! -f "$NBL_SHIM_SRC" ]; then
        missing="reference generated shim source missing: $NBL_SHIM_SRC"
    elif [ ! -f "$WEFT_RUNTIME_SRC" ]; then
        missing="Weft shim runtime source missing: $WEFT_RUNTIME_SRC"
    elif [ ! -x "$BUILD_DIR/weft-exec" ]; then
        missing="Weft guest-exec launcher missing: $BUILD_DIR/weft-exec"
    fi
    if [ -n "$missing" ]; then
        echo "[SKIP] real.soak: $missing"
        echo "[SKIP] real.soak: stage symlinks require the real app tree, Xvfb and the generated shim"
        echo "[SKIP] real.browser_engine_soak"
        return 0
    fi

    mkdir -p "$stage" "$TMP_DIR/home" "$TMP_DIR/xdg/run" \
             "$TMP_DIR/xdg/config" "$TMP_DIR/xdg/cache"
    # Copy the host executable itself (Electron resolves resources/$ORIGIN
    # relative to /proc/self/exe) and symlink the rest of the read-only app
    # tree.  Replace libbrowserengine.so with our Weft-backed shim and copy the
    # Weft runtime (including weft-exec) beside it.
    for entry in "$APP_DIR"/*; do
        local base
        base="$(basename "$entry")"
        if [ "$base" = "libbrowserengine.so" ] || [ "$base" = "baidunetdisk" ]; then
            continue
        fi
        ln -s "$entry" "$stage/$base"
    done
    if ! cp --reflink=auto --sparse=always "$APP_DIR/baidunetdisk" "$stage/baidunetdisk"; then
        echo "[FAIL] real.soak: failed to copy baidunetdisk host executable into stage"
        return 1
    fi
    chmod 0755 "$stage/baidunetdisk"
    mkdir -p "$stage/weft"
    cp -f "$BUILD_DIR/libweft.so" "$BUILD_DIR/libweft-engine.so" \
        "$BUILD_DIR/weft-exec" "$stage/weft/"
    if ! "$CC_BIN" -std=c11 -O2 -fPIC -shared \
        -I"$REPO_ROOT/include" -I"$WEFT_BRIDGE_DIR" \
        "$NBL_SHIM_SRC" "$WEFT_RUNTIME_SRC" \
        -L"$stage/weft" -Wl,-rpath,'$ORIGIN/weft' -Wl,--no-as-needed \
        -lweft -ldl -lpthread -o "$stage/libbrowserengine.so"; then
        echo "[FAIL] real.soak.compile: failed to build Weft-backed libbrowserengine.so shim"
        return 1
    fi

    local soak_home="$TMP_DIR/home"
    if [ -n "$SOAK_HOME" ]; then
        if [ ! -d "$SOAK_HOME" ]; then
            echo "[FAIL] real.soak: --soak-home is not a directory: $SOAK_HOME"
            return 1
        fi
        soak_home="$SOAK_HOME"
    fi

    local display_num="${WEFT_REAL_DISPLAY:-:97}"
    if ! DISPLAY="$display_num" xdpyinfo >/dev/null 2>&1; then
        Xvfb "$display_num" -screen 0 1280x800x24 -extension GLX \
            >"$TMP_DIR/xvfb.log" 2>&1 &
        XVFB_PID=$!
        sleep 1
    fi

    for d in $(dynarec_modes); do
        local run_dir="$TMP_DIR/run-dyn$d"
        local app_log="$run_dir/app.log"
        mkdir -p "$run_dir/home" "$run_dir/xdg/run" \
                 "$run_dir/xdg/config" "$run_dir/xdg/cache"
        local run_home="$soak_home"
        if [ -z "$SOAK_HOME" ]; then
            run_home="$run_dir/home"
        fi
        echo "[INFO] real.soak: dynarec=$d duration=${SOAK_DURATION}s display=$display_num home=$run_home"
        env -u LD_PRELOAD -u LD_LIBRARY_PATH \
            DISPLAY="$display_num" \
            HOME="$run_home" \
            XDG_CONFIG_HOME="$run_dir/xdg/config" \
            XDG_CACHE_HOME="$run_dir/xdg/cache" \
            XDG_RUNTIME_DIR="$run_dir/xdg/run" \
            BE_LIB_PATH="$REAL_LIB" \
            BE_WEFT_LIBRARY_PATH="/opt/baidunetdisk:/opt/baidunetdisk/x86_64:/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu:/usr/gnemul/lat-x86_64/usr/lib:/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu:/usr/gnemul/lat-x86_64/lib" \
            BE_WEFT_DYNAREC="$d" \
            BE_WEFT_EXIT_POLICY=park \
            BE_WEFT_LOG=1 \
            BE_DEBUG=1 \
            "$stage/baidunetdisk" --no-sandbox --disable-gpu \
            >"$app_log" 2>&1 &
        APP_PID=$!

        local saw_version=0 crashed=0 elapsed=0
        while [ "$elapsed" -lt "$SOAK_DURATION" ]; do
            if grep -q "browser engine version: 1.3.7.42" "$app_log" 2>/dev/null; then
                saw_version=1
            fi
            if ! kill -0 "$APP_PID" 2>/dev/null; then
                wait "$APP_PID" 2>/dev/null
                rc=$?
                APP_PID=""
                if [ "$rc" -ne 0 ] || [ "$elapsed" -lt "$SOAK_DURATION" ]; then
                    crashed=1
                    echo "[FAIL] real.soak.dyn$d: app exited early rc=$rc after ${elapsed}s (expected ${SOAK_DURATION}s)"
                fi
                break
            fi
            sleep 1
            elapsed=$((elapsed + 1))
        done
        if [ -n "$APP_PID" ]; then
            kill -TERM "$APP_PID" 2>/dev/null || true
            local w=0
            while kill -0 "$APP_PID" 2>/dev/null && [ "$w" -lt 5 ]; do
                sleep 1
                w=$((w + 1))
            done
            kill -KILL "$APP_PID" 2>/dev/null || true
            wait "$APP_PID" 2>/dev/null || true
            APP_PID=""
        fi

        if [ "$crashed" -eq 0 ] && grep -Eq "SIGSEGV|SIGABRT|Segmentation fault|core dumped" "$app_log"; then
            crashed=1
            echo "[FAIL] real.soak.dyn$d: crash marker found in app log"
        fi
        if pgrep -x be-server >/dev/null 2>&1; then
            echo "[FAIL] real.soak.dyn$d: unexpected be-server process"
            crashed=1
        fi
        if find "$run_dir/xdg/run" -type s 2>/dev/null | grep -q .; then
            echo "[FAIL] real.soak.dyn$d: unexpected UNIX socket in runtime dir"
            crashed=1
        fi
        if [ "$saw_version" -ne 1 ]; then
            echo "[FAIL] real.soak.dyn$d: engine version 1.3.7.42 not observed in app log"
            tail -40 "$app_log" >&2 || true
            crashed=1
        fi
        if [ "$crashed" -ne 0 ]; then
            echo "--- app log excerpt (dyn$d) ---" >&2
            grep -E "browser engine version|weft|SIGSEGV|Error:|FATAL|crash" "$app_log" | tail -40 >&2 || true
            return 1
        fi
        echo "[PASS] real.soak.dyn$d: ran ${SOAK_DURATION}s version=1.3.7.42 no-crash no-be-server no-socket"
    done
    echo "[PASS] real.browser_engine_soak"
    return 0
}

case "$MODE" in
    smoke)
        run_smoke
        exit $?
        ;;
    soak)
        run_soak
        exit $?
        ;;
    *)
        echo "[FAIL] real: unknown mode: $MODE" >&2
        exit 2
        ;;
esac
