#!/usr/bin/env bash
# Task 2.8 early spike: load the real libbrowserengine-x86_64.so through the 2.1
# libbox64 baseline and probe dynarec=0/1, host signal handlers and address space.
#
# This script NEVER modifies third_party/box64 and does NOT reconfigure/overwrite
# build/box64. If build/box64/libbox64.so is missing it builds an independent
# baseline under build/box64-2.8.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

REAL_LIB="${REAL_ENGINE_LIB:-/opt/baidunetdisk/libbrowserengine-x86_64.so}"
BOX64_BUILD="$ROOT/build/box64"
FALLBACK_BOX64_BUILD="$ROOT/build/box64-2.8"
WORK="$ROOT/build/spikes/real-engine-probe"

if [ ! -e "$REAL_LIB" ]; then
    echo "[SKIP] real engine library not found: $REAL_LIB"
    echo "[SKIP] reason: $REAL_LIB is required for the real-engine dynarec/signal/address-space probe"
    echo "real_engine_probe: SKIP"
    exit 0
fi
if [ ! -r "$REAL_LIB" ]; then
    echo "[SKIP] real engine library is not readable: $REAL_LIB"
    echo "real_engine_probe: SKIP"
    exit 0
fi

mkdir -p "$WORK"

echo "== [1/5] locate baseline libbox64.so (do not touch build/box64 if present) =="
if [ -s "$BOX64_BUILD/libbox64.so" ]; then
    LIBBOX64="$BOX64_BUILD/libbox64.so"
    echo "[skip] reusing existing $LIBBOX64"
else
    echo "[info] $BOX64_BUILD/libbox64.so missing; building isolated baseline in $FALLBACK_BOX64_BUILD"
    cmake -S third_party/box64 -B "$FALLBACK_BOX64_BUILD" \
        -DLIBBOX64=ON \
        -DLARCH64=ON \
        -DLARCH64_DYNAREC=ON \
        -DNOBOX64=ON \
        -DNOGIT=ON
    cmake --build "$FALLBACK_BOX64_BUILD" -j"$(nproc)"
    LIBBOX64="$FALLBACK_BOX64_BUILD/libbox64.so"
fi
if [ ! -s "$LIBBOX64" ]; then
    echo "[FAIL] baseline libbox64.so not available" >&2
    exit 1
fi
echo "[ok] $LIBBOX64"
echo "[info] box64 submodule commit: $(git -C third_party/box64 rev-parse HEAD 2>/dev/null || echo unknown)"
echo "[info] real engine: $REAL_LIB"
file "$REAL_LIB" || true

echo
echo "== [2/5] compile host probe (dlopen libbox64 + engine) =="
cat > "$WORK/probe_host.c" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define LIBBOX64_OK 0
typedef int (*libbox64_init_fn)(void);
typedef void (*libbox64_fini_fn)(void);
typedef int (*libbox64_add_path_fn)(const char *);
typedef void *(*libbox64_dlopen_fn)(const char *, int);
typedef int (*libbox64_dlclose_fn)(void *);
typedef void *(*libbox64_dlsym_fn)(void *, const char *);
typedef const char *(*libbox64_error_fn)(void);
typedef int (*libbox64_call_fn)(void *, const char *, const uint64_t *, uint64_t *, double *);

static const int kSigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGUSR1, SIGTERM};
#define NSIGS ((int)(sizeof(kSigs) / sizeof(kSigs[0])))
static struct sigaction g_custom[NSIGS];
static volatile sig_atomic_t g_custom_hits = 0;

static const char *signame(int sig)
{
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS:  return "SIGBUS";
    case SIGILL:  return "SIGILL";
    case SIGABRT: return "SIGABRT";
    case SIGUSR1: return "SIGUSR1";
    case SIGTERM: return "SIGTERM";
    default:      return "SIG?";
    }
}

static void custom_handler(int sig, siginfo_t *info, void *uc)
{
    (void)info;
    (void)uc;
    ++g_custom_hits;
    char buf[128];
    int n = snprintf(buf, sizeof(buf),
                     "[probe] custom handler invoked sig=%d (%s)\n",
                     sig, signame(sig));
    if (n > 0)
        (void)!write(2, buf, (size_t)n);
    if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGABRT)
        _exit(128 + sig);
}

static void install_custom_handlers(void)
{
    for (int i = 0; i < NSIGS; ++i) {
        memset(&g_custom[i], 0, sizeof(g_custom[i]));
        g_custom[i].sa_sigaction = custom_handler;
        g_custom[i].sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&g_custom[i].sa_mask);
        sigaction(kSigs[i], &g_custom[i], NULL);
    }
}

static const char *handler_state(const struct sigaction *sa)
{
    void *handler = (sa->sa_flags & SA_SIGINFO) ? (void *)sa->sa_sigaction
                                                : (void *)sa->sa_handler;
    if (sa->sa_flags & SA_SIGINFO) {
        if (handler == (void *)custom_handler)
            return "CUSTOM_SA_SIGINFO";
        return "OTHER_SA_SIGINFO";
    }
    if (sa->sa_handler == SIG_DFL)
        return "SIG_DFL";
    if (sa->sa_handler == SIG_IGN)
        return "SIG_IGN";
    if (handler == (void *)custom_handler)
        return "CUSTOM";
    return "OTHER";
}

static void snapshot_signals(const char *when)
{
    printf("SIGNAL_SNAPSHOT %s\n", when);
    fflush(stdout);
    for (int i = 0; i < NSIGS; ++i) {
        struct sigaction cur;
        memset(&cur, 0, sizeof(cur));
        if (sigaction(kSigs[i], NULL, &cur) != 0) {
            printf("  signal %s(%d): sigaction query failed errno=%d\n",
                   signame(kSigs[i]), kSigs[i], errno);
            continue;
        }
        void *handler = (cur.sa_flags & SA_SIGINFO) ? (void *)cur.sa_sigaction
                                                    : (void *)cur.sa_handler;
        printf("  signal %s(%d): state=%s handler=%p flags=0x%x mask_nonempty=%d\n",
               signame(kSigs[i]), kSigs[i], handler_state(&cur), handler,
               (unsigned)cur.sa_flags,
               sigismember(&cur.sa_mask, kSigs[i]) ? 1 : 0);
    }
    fflush(stdout);
}

static void print_maps_summary(uintptr_t premap_addr, size_t premap_len)
{
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) {
        printf("MAPS_SUMMARY unavailable errno=%d\n", errno);
        return;
    }
    char line[1024];
    int total = 0, hi = 0, engine_file = 0, box_file = 0, overlap = 0;
    int premap_containing = 0, premap_extended = 0;
    printf("MAPS_SUMMARY premap=%p..%p\n", (void *)premap_addr,
           (void *)(premap_addr + premap_len));
    while (fgets(line, sizeof(line), f)) {
        ++total;
        unsigned long long start = 0, end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &start, &end, perms) != 3)
            continue;
        if (strstr(line, "libbrowserengine-x86_64.so"))
            ++engine_file;
        if (strstr(line, "libbox64.so"))
            ++box_file;
        int contains_premap = premap_len &&
            start <= (unsigned long long)premap_addr &&
            end >= (unsigned long long)(premap_addr + premap_len);
        if (contains_premap) {
            ++premap_containing;
            if (start != (unsigned long long)premap_addr ||
                end != (unsigned long long)(premap_addr + premap_len))
                ++premap_extended;
            printf("  premap-map %p-%p %s\n", (void *)(uintptr_t)start,
                   (void *)(uintptr_t)end, perms);
        } else if (premap_len &&
            start < (unsigned long long)(premap_addr + premap_len) &&
            end > (unsigned long long)premap_addr) {
            ++overlap;
            printf("  PREMAP_OVERLAP %p-%p %s\n", (void *)(uintptr_t)start,
                   (void *)(uintptr_t)end, perms);
        }
        if (start >= 0x10000000000ULL) {
            ++hi;
            if (hi <= 10)
                printf("  high-map %p-%p %s\n", (void *)(uintptr_t)start,
                       (void *)(uintptr_t)end, perms);
        }
        if (strstr(line, "libbrowserengine-x86_64.so") ||
            strstr(line, "libbox64.so")) {
            printf("  file-map %p-%p %s\n", (void *)(uintptr_t)start,
                   (void *)(uintptr_t)end, perms);
        }
    }
    fclose(f);
    printf("  totals: maps=%d high_ge_0x10000000000=%d engine_file_maps=%d "
           "libbox64_file_maps=%d premap_containing=%d premap_extended=%d "
           "premap_overlap=%d\n",
           total, hi, engine_file, box_file, premap_containing,
           premap_extended, overlap);
    fflush(stdout);
}

static int verify_premap(const unsigned char *p, size_t len, unsigned char pat)
{
    for (size_t i = 0; i < len; i += 4096) {
        if (p[i] != pat)
            return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <libbox64.so> <real-engine.so> [skip-param]\n",
                argv[0]);
        return 2;
    }
    const char *libbox64_path = argv[1];
    const char *engine_path = argv[2];
    int skip_param = (argc > 3 && strcmp(argv[3], "skip-param") == 0);

    printf("PROBE pid=%d dynarec_env=%s\n", (int)getpid(),
           getenv("BOX64_DYNAREC") ? getenv("BOX64_DYNAREC") : "(unset)");
    fflush(stdout);

    /* Pre-reserve a reasonably large host anonymous mapping before loading
     * box64/engine, and fill it with a pattern to detect accidental revision. */
    const size_t premap_len = 64u * 1024u * 1024u;
    unsigned char *premap = mmap(NULL, premap_len, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int premap_ok = (premap != MAP_FAILED);
    unsigned char pat = 0xA5;
    if (premap_ok) {
        for (size_t i = 0; i < premap_len; i += 4096)
            premap[i] = pat;
        printf("PREMAP ok addr=%p len=%zu\n", (void *)premap, premap_len);
    } else {
        printf("PREMAP failed errno=%d\n", errno);
    }
    fflush(stdout);

    install_custom_handlers();
    snapshot_signals("after_install_before_dlopen_libbox64");

    void *boxdl = dlopen(libbox64_path, RTLD_NOW | RTLD_LOCAL);
    if (!boxdl) {
        printf("DLOPEN_LIBBOX64_FAILED: %s\n", dlerror());
        return 3;
    }
    printf("DLOPEN_LIBBOX64_OK handle=%p\n", boxdl);
    fflush(stdout);
    snapshot_signals("after_dlopen_libbox64_before_init");

    libbox64_init_fn box_init = (libbox64_init_fn)dlsym(boxdl, "libbox64_init");
    libbox64_fini_fn box_fini = (libbox64_fini_fn)dlsym(boxdl, "libbox64_fini");
    libbox64_add_path_fn box_add_path = (libbox64_add_path_fn)dlsym(boxdl, "libbox64_add_library_path");
    libbox64_dlopen_fn box_dlopen = (libbox64_dlopen_fn)dlsym(boxdl, "libbox64_dlopen");
    libbox64_dlclose_fn box_dlclose = (libbox64_dlclose_fn)dlsym(boxdl, "libbox64_dlclose");
    libbox64_dlsym_fn box_dlsym = (libbox64_dlsym_fn)dlsym(boxdl, "libbox64_dlsym");
    libbox64_error_fn box_error = (libbox64_error_fn)dlsym(boxdl, "libbox64_error");
    libbox64_call_fn box_call = (libbox64_call_fn)dlsym(boxdl, "libbox64_call");
    if (!box_init || !box_fini || !box_add_path || !box_dlopen || !box_dlclose ||
        !box_dlsym || !box_error || !box_call) {
        printf("LIBBOX64_DLSYM_FAILED: %s\n", dlerror());
        return 3;
    }

    int rc = box_init();
    printf("LIBBOX64_INIT rc=%d err=%s\n", rc, box_error());
    fflush(stdout);
    if (rc != LIBBOX64_OK)
        return 4;
    snapshot_signals("after_libbox64_init");

    const char *extra_paths[] = {
        "/opt/baidunetdisk",
        "/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu",
        "/usr/gnemul/lat-x86_64/usr/lib",
        "/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu",
        "/usr/gnemul/lat-x86_64/lib",
    };
    for (size_t i = 0; i < sizeof(extra_paths) / sizeof(extra_paths[0]); ++i)
        (void)box_add_path(extra_paths[i]);

    void *eh = box_dlopen(engine_path, 2 | 0x100 /* RTLD_NOW|RTLD_GLOBAL */);
    printf("ENGINE_DLOPEN handle=%p err=%s\n", eh, eh ? "" : box_error());
    fflush(stdout);
    if (!eh) {
        box_fini();
        return 5;
    }
    snapshot_signals("after_engine_dlopen");

    void *get_version = box_dlsym(eh, "browser_engine_get_version");
    void *get_param = box_dlsym(eh, "browser_engine_get_param_by_id");
    void *engine_free = box_dlsym(eh, "browser_engine_free");
    printf("SYMBOLS get_version=%p get_param_by_id=%p browser_engine_free=%p\n",
           get_version, get_param, engine_free);
    fflush(stdout);

    int version_ok = 0, param_called = 0, free_ok = 0;
    uint64_t ret = 0;
    double dret = 0.0;

    if (get_version) {
        rc = box_call(get_version, "p", NULL, &ret, &dret);
        const char *ver = (const char *)(uintptr_t)ret;
        printf("GET_VERSION rc=%d ptr=%p str=\"%s\"\n", rc, ver,
               ver ? ver : "(null)");
        if (rc == LIBBOX64_OK && ver && strcmp(ver, "1.3.7.42") == 0)
            version_ok = 1;
        fflush(stdout);
    } else {
        printf("GET_VERSION missing symbol\n");
    }

    if (!skip_param && get_param) {
        int32_t status = -1;
        uint64_t args[2] = {0, (uint64_t)(uintptr_t)&status};
        param_called = 1;
        rc = box_call(get_param, "pip", args, &ret, &dret);
        char *val = (char *)(uintptr_t)ret;
        printf("GET_PARAM rc=%d ptr=%p status=%d str=\"%s\"\n", rc, val,
               (int)status, val ? val : "(null)");
        fflush(stdout);
        if (val && engine_free) {
            uint64_t fargs[1] = {(uint64_t)(uintptr_t)val};
            uint64_t fret = 0;
            int frc = box_call(engine_free, "Ip", fargs, &fret, &dret);
            printf("ENGINE_FREE rc=%d value=%llu\n", frc,
                   (unsigned long long)fret);
            free_ok = (frc == LIBBOX64_OK);
            fflush(stdout);
        } else if (!val) {
            free_ok = 1;
        }
        /* Exercise the getter/FreeStr pair repeatedly so dynarec has to
         * execute real engine code, not just a trivially short function. */
        int loop_fail = 0;
        for (int i = 0; i < 100; ++i) {
            int32_t st = -1;
            uint64_t a[2] = {0, (uint64_t)(uintptr_t)&st};
            uint64_t r = 0;
            int lrc = box_call(get_param, "pip", a, &r, &dret);
            char *v = (char *)(uintptr_t)r;
            if (lrc != LIBBOX64_OK) {
                ++loop_fail;
                continue;
            }
            if (v) {
                if (!engine_free) {
                    ++loop_fail;
                    continue;
                }
                uint64_t fa[1] = {(uint64_t)(uintptr_t)v};
                uint64_t fr = 0;
                if (box_call(engine_free, "Ip", fa, &fr, &dret) != LIBBOX64_OK)
                    ++loop_fail;
            }
        }
        printf("GET_PARAM_LOOP n=100 failures=%d\n", loop_fail);
        fflush(stdout);
        if (loop_fail)
            free_ok = 0;
    }

    if (premap_ok) {
        int unchanged = (verify_premap(premap, premap_len, pat) == 0);
        printf("PREMAP_CHECK unchanged=%d\n", unchanged);
    }
    print_maps_summary(premap_ok ? (uintptr_t)premap : 0,
                       premap_ok ? premap_len : 0);
    snapshot_signals("after_engine_calls");

    printf("PROBE_RESULT version_ok=%d param_called=%d free_ok=%d\n",
           version_ok, param_called, free_ok);
    fflush(stdout);

    printf("ENGINE_DLCLOSE rc=%d\n", box_dlclose(eh));
    fflush(stdout);
    box_fini();
    printf("LIBBOX64_FINI_OK\n");
    fflush(stdout);
    snapshot_signals("after_libbox64_fini");
    if (premap_ok)
        munmap(premap, premap_len);

    return (version_ok && (skip_param || !param_called || free_ok)) ? 0 : 6;
}
EOF

gcc -std=c11 -O2 -Wall -Wextra -o "$WORK/probe_host" "$WORK/probe_host.c" -ldl

echo
echo "== [3/5] probe real engine with BOX64_DYNAREC=0/1 (timeout guarded) =="
GUEST_PATH="/opt/baidunetdisk:/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu:/usr/gnemul/lat-x86_64/usr/lib:/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu:/usr/gnemul/lat-x86_64/lib"

run_probe() {
    local dyn="$1"
    local out="$WORK/probe_dyn${dyn}.out"
    local log="$WORK/probe_dyn${dyn}.combined"
    local rc=0
    echo "--- dynarec=$dyn ---"
    set +e
    timeout -k 3 30 env \
        BOX64_DYNAREC="$dyn" \
        BOX64_PREFER_EMULATED=1 \
        BOX64_LD_LIBRARY_PATH="$GUEST_PATH" \
        BOX64_NOBANNER=1 \
        BOX64_LOG="${BOX64_LOG:-0}" \
        "$WORK/probe_host" "$LIBBOX64" "$REAL_LIB" >"$out" 2>&1
    rc=$?
    set -e
    cat "$out"
    {
        echo "PROBE_EXIT dynarec=$dyn rc=$rc$( [ "$rc" -eq 124 ] && printf ' (timeout)' || true )"
        if [ "$rc" -gt 128 ] && [ "$rc" -ne 137 ]; then
            echo "PROBE_SIGNAL dynarec=$dyn signal=$((rc - 128))"
        fi
    } | tee -a "$out"
    cp "$out" "$log"
    echo "$rc" > "$WORK/probe_dyn${dyn}.rc"
    return 0
}

run_probe 0
run_probe 1

echo
echo "== [4/5] ASLR / address-space stability across fresh processes (dynarec=0) =="
ASLR_OUT="$WORK/aslr_runs.txt"
: > "$ASLR_OUT"
ASLR_FAILS=0
for i in 1 2 3 4 5; do
    out="$WORK/aslr_run${i}.out"
    rc=0
    set +e
    timeout -k 3 30 env \
        BOX64_DYNAREC=0 \
        BOX64_PREFER_EMULATED=1 \
        BOX64_LD_LIBRARY_PATH="$GUEST_PATH" \
        BOX64_NOBANNER=1 \
        BOX64_LOG="${BOX64_LOG:-0}" \
        "$WORK/probe_host" "$LIBBOX64" "$REAL_LIB" >"$out" 2>&1
    rc=$?
    set -e
    ver=$(grep -m1 '^GET_VERSION ' "$out" || true)
    premap=$(grep -m1 '^PREMAP ' "$out" || true)
    premap_map=$(grep -m1 'premap-map' "$out" || true)
    precheck=$(grep -m1 '^PREMAP_CHECK ' "$out" || true)
    highfirst=$(grep -m1 'high-map' "$out" || true)
    totals=$(grep -m1 'totals:' "$out" || true)
    result=$(grep -m1 '^PROBE_RESULT ' "$out" || true)
    {
        echo "RUN $i: rc=$rc"
        echo "  $ver"
        echo "  $premap"
        echo "  $premap_map"
        echo "  $precheck"
        echo "  $highfirst"
        echo "  $totals"
        echo "  $result"
    } | tee -a "$ASLR_OUT"
    if [ "$rc" -ne 0 ] || ! grep -q 'version_ok=1' "$out"; then
        ASLR_FAILS=$((ASLR_FAILS + 1))
    fi
done
echo "ASLR_SUMMARY runs=5 failures=$ASLR_FAILS (results in $ASLR_OUT)"

echo
echo "== [5/5] summary =="
echo "Key evidence files:"
echo "  $WORK/probe_dyn0.combined"
echo "  $WORK/probe_dyn1.combined"
echo "  $WORK/aslr_runs.txt"

RC0=$(cat "$WORK/probe_dyn0.rc" 2>/dev/null || echo unknown)
if grep -q 'GET_VERSION .*1\.3\.7\.42' "$WORK/probe_dyn0.combined" && [ "$RC0" = "0" ]; then
    echo "DYNAREC0: version probe OK (expected 1.3.7.42, rc=0)"
else
    echo "DYNAREC0: BLOCKED - version probe failed on dynarec=0 (rc=$RC0, see $WORK/probe_dyn0.combined)"
fi
if grep -q 'PROBE_RESULT .*version_ok=1' "$WORK/probe_dyn1.combined" && \
   grep -q 'LIBBOX64_FINI_OK' "$WORK/probe_dyn1.combined"; then
    echo "DYNAREC1: completed without crash"
else
    echo "DYNAREC1: did not complete cleanly (crash/signal or call failure; see $WORK/probe_dyn1.combined)"
fi

echo "real_engine_probe: DONE"
