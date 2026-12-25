#!/usr/bin/env bash
set -u
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
INITIAL_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPO_ROOT="$(cd "$INITIAL_DIR/../.." && pwd)"
BUILD_DIR="${WEFT_BUILD_DIR:-$REPO_ROOT/build}"
CC_BIN="${CC:-cc}"
ZIG_BIN="${ZIG:-zig}"

COMPILE_ONLY=0
for arg in "$@"; do
    case "$arg" in
        --compile) COMPILE_ONLY=1 ;;
        --no-fork) ;;
        *) echo "[FAIL] guest_exec: unknown argument: $arg" >&2; exit 2 ;;
    esac
done
if [ "${WEFT_COMPILE_ONLY:-0}" = "1" ]; then COMPILE_ONLY=1; fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/weft-guest-exec.XXXXXX")" || exit 1
trap 'rm -rf "$TMP_DIR"' EXIT INT TERM

APP_DIR="$TMP_DIR/app"
FAKE_LIB_DIR="$TMP_DIR/fake-lib"
FAKE_DEP_DIR="$TMP_DIR/fake-dep"
WORK_DIR="$TMP_DIR/work"
PATH1="$TMP_DIR/path1"
PATH2="$TMP_DIR/path2"
mkdir -p "$APP_DIR" "$FAKE_LIB_DIR" "$FAKE_DEP_DIR" "$WORK_DIR" "$PATH1" "$PATH2"

build_guest_so() {
    local src="$1" out="$2"; shift 2
    "$INITIAL_DIR/build_guest.sh" "$src" "$out" "$@"
}
build_guest_exe() {
    local src="$1" out="$2"; shift 2
    "$ZIG_BIN" cc -target x86_64-linux-gnu -O2 "$@" -o "$out" "$src"
}

GUEST_SO="$APP_DIR/guest_driver.so"
HELPER="$APP_DIR/helper_exe"
HELPER_DEP="$APP_DIR/helper_dep"
HELPER_MISSING="$APP_DIR/helper_missing_dep"
HELPER_BAD_DEP="$APP_DIR/helper_bad_dep"
HELPER_MISSING_DEEP="$APP_DIR/helper_missing_deep"
PROC_SELF_EXE="$APP_DIR/proc_self_exe"
LINGER_HELPER="$APP_DIR/linger_helper"
NATIVE="$TMP_DIR/native_helper"
SCRIPT_X86="$WORK_DIR/script_x86"
SCRIPT_HOST="$WORK_DIR/script_host"
SCRIPT_MULTI="$WORK_DIR/script_multi"
SCRIPT_INNER="$WORK_DIR/script_inner"
SCRIPT_LOOP="$WORK_DIR/script_loop"
SCRIPT_MISSING="$WORK_DIR/script_missing"
PATH_ALL_EACCES="$TMP_DIR/path_all_eacces"

if ! build_guest_so "$SCRIPT_DIR/guest_driver.c" "$GUEST_SO"; then
    echo "[FAIL] guest_exec.compile: guest_driver.so build failed"; exit 1
fi
if ! build_guest_so "$SCRIPT_DIR/guest_dep.c" "$APP_DIR/libweft_test_dep.so"; then
    echo "[FAIL] guest_exec.compile: dep build failed"; exit 1
fi
if ! build_guest_so "$SCRIPT_DIR/guest_dep.c" "$FAKE_DEP_DIR/libweft_test_dep.so" -DDEP_VALUE=999; then
    echo "[FAIL] guest_exec.compile: fake dep build failed"; exit 1
fi
if ! build_guest_so "$SCRIPT_DIR/guest_dep.c" "$APP_DIR/libweft_missing_dep.so"; then
    echo "[FAIL] guest_exec.compile: missing dep build failed"; exit 1
fi
if ! build_guest_so "$SCRIPT_DIR/guest_dep.c" "$APP_DIR/libweft_baddep.so"; then
    echo "[FAIL] guest_exec.compile: bad dep build failed"; exit 1
fi
if ! build_guest_exe "$SCRIPT_DIR/helper_exe.c" "$HELPER"; then
    echo "[FAIL] guest_exec.compile: helper_exe build failed"; exit 1
fi
if ! build_guest_exe "$SCRIPT_DIR/helper_dep.c" "$HELPER_DEP" -L"$APP_DIR" -lweft_test_dep; then
    echo "[FAIL] guest_exec.compile: helper_dep build failed"; exit 1
fi
if ! build_guest_exe "$SCRIPT_DIR/helper_dep.c" "$HELPER_MISSING" -L"$APP_DIR" -lweft_missing_dep; then
    echo "[FAIL] guest_exec.compile: helper_missing_dep build failed"; exit 1
fi
if ! build_guest_exe "$SCRIPT_DIR/helper_bad_dep.c" "$HELPER_BAD_DEP" \
    -L"$APP_DIR" -lweft_baddep -Wl,--disable-new-dtags,-rpath,'$ORIGIN'; then
    echo "[FAIL] guest_exec.compile: helper_bad_dep build failed"; exit 1
fi
printf 'not a real shared object\n' > "$APP_DIR/libweft_baddep.so"
if ! build_guest_so "$SCRIPT_DIR/guest_dep.c" "$APP_DIR/libweft_chain_missing.so"; then
    echo "[FAIL] guest_exec.compile: chain missing dep build failed"; exit 1
fi
if ! build_guest_so "$SCRIPT_DIR/chain_dep.c" "$APP_DIR/libweft_chain.so" \
    -L"$APP_DIR" -lweft_chain_missing -Wl,--disable-new-dtags,-rpath,'$ORIGIN'; then
    echo "[FAIL] guest_exec.compile: chain dep build failed"; exit 1
fi
if ! build_guest_exe "$SCRIPT_DIR/helper_chain.c" "$HELPER_MISSING_DEEP" \
    -L"$APP_DIR" -lweft_chain -Wl,--disable-new-dtags,-rpath,'$ORIGIN'; then
    echo "[FAIL] guest_exec.compile: helper_missing_deep build failed"; exit 1
fi
rm -f "$APP_DIR/libweft_chain_missing.so"
if ! build_guest_exe "$SCRIPT_DIR/proc_self_exe.c" "$PROC_SELF_EXE"; then
    echo "[FAIL] guest_exec.compile: proc_self_exe build failed"; exit 1
fi
if ! build_guest_exe "$SCRIPT_DIR/linger_helper.c" "$LINGER_HELPER"; then
    echo "[FAIL] guest_exec.compile: linger_helper build failed"; exit 1
fi
rm -f "$APP_DIR/libweft_missing_dep.so"
mkdir -p "$PATH_ALL_EACCES"
printf 'not executable\n' > "$PATH_ALL_EACCES/myprog"
chmod 0644 "$PATH_ALL_EACCES/myprog"
if ! "$CC_BIN" -std=c11 -O2 "$SCRIPT_DIR/native_helper.c" -o "$NATIVE"; then
    echo "[FAIL] guest_exec.compile: native helper build failed"; exit 1
fi
if ! "$CC_BIN" -std=c11 -Wall -Wextra -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
    -c "$SCRIPT_DIR/host_runner.c" -o "$TMP_DIR/host_runner.o"; then
    echo "[FAIL] guest_exec.compile: host_runner syntax check failed"; exit 1
fi
if ! "$CC_BIN" -std=c11 -Wall -Wextra -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
    -c "$SCRIPT_DIR/exec_main_probe.c" -o "$TMP_DIR/exec_main_probe.o"; then
    echo "[FAIL] guest_exec.compile: exec_main_probe syntax check failed"; exit 1
fi
if ! build_guest_exe "$SCRIPT_DIR/minimal_loop.S" "$TMP_DIR/minimal_loop" \
    -nostdlib -static -Wl,-e,_start; then
    echo "[FAIL] guest_exec.compile: minimal_loop build failed"; exit 1
fi
if [ "$COMPILE_ONLY" -eq 1 ]; then
    echo "[PASS] guest_exec.compile"
    exit 0
fi

printf '#!/bin/sh\necho SHELL_OK\n' > "$SCRIPT_HOST"
chmod +x "$SCRIPT_HOST"
printf '#!%s\necho ignored\n' "$HELPER" > "$SCRIPT_X86"
chmod +x "$SCRIPT_X86"
printf '#!%s opt2\nignored\n' "$HELPER" > "$SCRIPT_INNER"
chmod +x "$SCRIPT_INNER"
printf '#!%s opt1\nignored\n' "$SCRIPT_INNER" > "$SCRIPT_MULTI"
chmod +x "$SCRIPT_MULTI"
printf '#!%s\nignored\n' "$SCRIPT_LOOP" > "$SCRIPT_LOOP"
chmod +x "$SCRIPT_LOOP"
printf '#!/nonexistent/weft-ia32-interp\nignored\n' > "$SCRIPT_MISSING"
chmod +x "$SCRIPT_MISSING"
cp "$HELPER" "$WORK_DIR/-weird"
chmod +x "$WORK_DIR/-weird"
printf 'not executable\n' > "$PATH1/myprog"
chmod 0644 "$PATH1/myprog"
cp "$HELPER" "$PATH2/myprog"
chmod +x "$PATH2/myprog"
cp "$HELPER" "$TMP_DIR/setuid_helper"
chmod u+s "$TMP_DIR/setuid_helper"
printf 'not a real shared object\n' > "$FAKE_LIB_DIR/libweft-engine.so"

RUNNER="$TMP_DIR/host_runner"
if [ ! -f "$BUILD_DIR/libweft.so" ]; then
    echo "[FAIL] guest_exec.link: missing $BUILD_DIR/libweft.so"; exit 1
fi
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
    "$SCRIPT_DIR/host_runner.c" -L "$BUILD_DIR" -Wl,--no-as-needed -lweft \
    -Wl,-rpath,"$BUILD_DIR" -lpthread -ldl -o "$RUNNER"; then
    echo "[FAIL] guest_exec.link: host link failed"; exit 1
fi

COMMON_ARGS=(
    --guest "$GUEST_SO"
    --helper "$HELPER"
    --helper-dep "$HELPER_DEP"
    --helper-missing-dep "$HELPER_MISSING"
    --helper-bad-dep "$HELPER_BAD_DEP"
    --helper-missing-deep "$HELPER_MISSING_DEEP"
    --proc-self-exe "$PROC_SELF_EXE"
    --linger-helper "$LINGER_HELPER"
    --native "$NATIVE"
    --work-dir "$WORK_DIR"
    --fake-lib-dir "$FAKE_LIB_DIR"
    --path1 "$PATH1"
    --path2 "$PATH2"
    --path-all-eacces "$PATH_ALL_EACCES"
    --setuid "$TMP_DIR/setuid_helper"
    --script-x86 "$SCRIPT_X86"
    --script-host "$SCRIPT_HOST"
    --script-multi "$SCRIPT_MULTI"
    --script-inner "$SCRIPT_INNER"
    --script-loop "$SCRIPT_LOOP"
    --script-missing "$SCRIPT_MISSING"
)

# Normal default-config run (excludes explicit-path-only case).
timeout -k 5 120 "$RUNNER" "${COMMON_ARGS[@]}" --case default
rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] guest_exec.timeout"
    exit 1
fi
if [ "$rc" -ne 0 ]; then
    exit "$rc"
fi

# Explicit library_paths isolation run from a cwd containing a fake dep.
(
    cd "$FAKE_DEP_DIR" && exec timeout -k 5 60 "$RUNNER" \
        "${COMMON_ARGS[@]}" --libpaths "$APP_DIR" --case guest_exec.dep_explicit
)
rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "[FAIL] guest_exec.timeout_explicit"
    exit 1
fi
if [ "$rc" -ne 0 ]; then
    exit "$rc"
fi

# Sibling helper missing: temp runtime dir without weft-exec; PATH fake must not run.
RT_DIR="$TMP_DIR/runtime_noexec"
FAKE_PATH="$TMP_DIR/fake-path"
mkdir -p "$RT_DIR" "$FAKE_PATH"
cp "$BUILD_DIR/libweft.so" "$BUILD_DIR/libweft-engine.so" "$RT_DIR/"
printf '#!/bin/sh\ntouch "%s/fake-ran"\n' "$TMP_DIR" > "$FAKE_PATH/weft-exec"
chmod +x "$FAKE_PATH/weft-exec"
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
    "$SCRIPT_DIR/host_runner.c" -L "$RT_DIR" -Wl,--no-as-needed -lweft \
    -Wl,-rpath,"$RT_DIR" -lpthread -ldl -o "$TMP_DIR/runner_noexec"; then
    echo "[FAIL] guest_exec.link: noexec runner link failed"; exit 1
fi
PATH="$FAKE_PATH:$PATH" timeout -k 5 30 "$TMP_DIR/runner_noexec" \
    "${COMMON_ARGS[@]}" --case guest_exec.helper_missing
rc=$?
if [ "$rc" -ne 0 ] || [ -e "$TMP_DIR/fake-ran" ]; then
    echo "[FAIL] guest_exec.helper_missing_path_guard"
    exit 1
fi

# Symlink/moved runtime directory: sibling weft-exec is a dangling symlink and
# must fail closed without consulting PATH.
RT_SYM="$TMP_DIR/runtime_symlink"
mkdir -p "$RT_SYM"
cp "$BUILD_DIR/libweft.so" "$BUILD_DIR/libweft-engine.so" "$RT_SYM/"
ln -s /nonexistent/moved/weft-exec "$RT_SYM/weft-exec"
if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
    "$SCRIPT_DIR/host_runner.c" -L "$RT_SYM" -Wl,--no-as-needed -lweft \
    -Wl,-rpath,"$RT_SYM" -lpthread -ldl -o "$TMP_DIR/runner_symlink"; then
    echo "[FAIL] guest_exec.link: symlink runner link failed"; exit 1
fi
PATH="$FAKE_PATH:$PATH" timeout -k 5 30 "$TMP_DIR/runner_symlink" \
    "${COMMON_ARGS[@]}" --case guest_exec.helper_missing
rc=$?
if [ "$rc" -ne 0 ] || [ -e "$TMP_DIR/fake-ran" ]; then
    echo "[FAIL] guest_exec.helper_symlink_moved_fails_closed"
    exit 1
fi

# Real weft-exec ignores a hostile LD_LIBRARY_PATH because it uses DT_RPATH
# with $ORIGIN (not DT_RUNPATH).
if [ -x "$BUILD_DIR/weft-exec" ]; then
    STAGE_DIR="$TMP_DIR/stage"
    mkdir -p "$STAGE_DIR"
    cp "$BUILD_DIR/weft-exec" "$BUILD_DIR/libweft-engine.so" "$STAGE_DIR/"
    set +e
    LD_LIBRARY_PATH="$FAKE_LIB_DIR" timeout -k 5 10 "$STAGE_DIR/weft-exec" \
        >"$TMP_DIR/hijack.out" 2>"$TMP_DIR/hijack.err"
    hrc=$?
    set -e
    if [ "$hrc" -ne 125 ]; then
        echo "[FAIL] guest_exec.ld_library_path_hijack rc=$hrc"
        cat "$TMP_DIR/hijack.err" >&2
        exit 1
    fi
    if grep -q 'error while loading shared libraries' "$TMP_DIR/hijack.err"; then
        echo "[FAIL] guest_exec.ld_library_path_hijack loaded fake engine"
        cat "$TMP_DIR/hijack.err" >&2
        exit 1
    fi
fi

# Engine entry-point lifecycle: invalid-config rollback/retry and one-shot
# double-init rejection (uses the internal engine library directly).
if [ -f "$BUILD_DIR/libweft-engine.so" ] && [ -x "$TMP_DIR/minimal_loop" ]; then
    if ! "$CC_BIN" -std=c11 -Wall -Wextra -O2 -I "$REPO_ROOT/include" -I "$INITIAL_DIR" \
        "$SCRIPT_DIR/exec_main_probe.c" -L "$BUILD_DIR" \
        -Wl,--no-as-needed -lweft-engine -Wl,-rpath,"$BUILD_DIR" \
        -lpthread -ldl -o "$TMP_DIR/exec_main_probe"; then
        echo "[FAIL] guest_exec.link: exec_main_probe link failed"; exit 1
    fi
    if ! timeout -k 5 60 "$TMP_DIR/exec_main_probe" \
        --loop "$TMP_DIR/minimal_loop" >"$TMP_DIR/exec_main_probe.out" 2>&1; then
        cat "$TMP_DIR/exec_main_probe.out" >&2
        echo "[FAIL] guest_exec.exec_main_lifecycle"
        exit 1
    fi
    if ! grep -q 'guest_exec.exec_main_double_init_rejected' "$TMP_DIR/exec_main_probe.out"; then
        cat "$TMP_DIR/exec_main_probe.out" >&2
        echo "[FAIL] guest_exec.exec_main_double_init_missing"
        exit 1
    fi
fi

# Bad/truncated private config is rejected with internal error code 125.
if [ -x "$BUILD_DIR/weft-exec" ]; then
    printf 'bad-config' > "$TMP_DIR/bad.cfg"
    set +e
    timeout 5 "$BUILD_DIR/weft-exec" >/dev/null 2>&1
    c1=$?
    timeout 5 bash -c 'exec 3<"$1"; "$2" --weft-exec-config-fd=3' _ \
        "$TMP_DIR/bad.cfg" "$BUILD_DIR/weft-exec" >/dev/null 2>&1
    c2=$?
    set -e
    if [ "$c1" -ne 125 ] || [ "$c2" -ne 125 ]; then
        echo "[FAIL] guest_exec.bad_config_protocol c1=$c1 c2=$c2"
        exit 1
    fi
fi
exit 0
