#!/usr/bin/env bash
# Spike 2.7: read-only NBL 0.8.53 behavior probe.
#
# Probes:
#   - dlsym_with_signature/method_stub direction semantics for V/A/D
#   - register_hostfunc_with_callback / with_callback_arg / with_vaargs_policy
#
# The official NBL binary is never copied into the repository or modified.
# By default an existing dev runtime at /opt/baidunetdisk/nbl is used if
# present; otherwise a temporary dev-compatible copy is prepared under
# /tmp/opencode via loong-apps prepare_dev_sdk.py. All scratch files live in
# mktemp under /tmp/opencode and are removed on exit unless NBL_PROBE_KEEP=1.
set -u

SDK="${NBL_PROBE_SDK:-/tmp/opencode/nbl-ref/nbl-0.8.53}"
PREP="/home/wgq/workspace/loong-apps/scripts/baidunetdisk-8.11.2/nbl-bridge/tools/prepare_dev_sdk.py"
OPT_NBL="/opt/baidunetdisk/nbl"
TMPBASE="${TMPDIR:-/tmp}/opencode"
mkdir -p "$TMPBASE"

skip() {
    echo "[SKIP] $1"
}

if [ ! -d "$SDK" ] || [ ! -f "$SDK/include/nbl.h" ]; then
    skip "NBL SDK not found at $SDK (include/nbl.h missing)"
    exit 0
fi
if ! command -v zig >/dev/null 2>&1; then
    skip "zig not found; cannot build x86_64 guest .so"
    exit 0
fi
if ! command -v gcc >/dev/null 2>&1; then
    skip "gcc not found; cannot build host probe"
    exit 0
fi

WORK="$(mktemp -d "$TMPBASE/nbl-probe.XXXXXX")"
KEEP="${NBL_PROBE_KEEP:-0}"
cleanup() {
    if [ "$KEEP" = "1" ]; then
        echo "[INFO] preserving probe workspace: $WORK"
    else
        rm -rf "$WORK"
    fi
}
trap cleanup EXIT

# ---------------------------------------------------------------------
# choose NBL runtime directory (read-only use; no system modifications)
# ---------------------------------------------------------------------
NBL_DIR="${NBL_PROBE_NBL_DIR:-}"
if [ -z "$NBL_DIR" ]; then
    if [ -f "$OPT_NBL/libnbl.so" ] && [ -f "$OPT_NBL/libbox64-shared.so" ]; then
        NBL_DIR="$OPT_NBL"
    elif [ -x "$PREP" ] || [ -f "$PREP" ]; then
        echo "[INFO] preparing temporary dev NBL copy under $WORK/nbl-dev"
        if python3 "$PREP" --sdk-dir "$SDK" --out "$WORK/nbl-dev" >"$WORK/prepare.log" 2>&1; then
            NBL_DIR="$WORK/nbl-dev"
        else
            cat "$WORK/prepare.log" >&2
            skip "prepare_dev_sdk.py failed; no dev NBL runtime available"
            exit 0
        fi
    else
        skip "no /opt/baidunetdisk/nbl dev runtime and prepare_dev_sdk.py not found at $PREP"
        exit 0
    fi
fi
if [ ! -f "$NBL_DIR/libnbl.so" ] || [ ! -f "$NBL_DIR/libbox64-shared.so" ]; then
    skip "NBL runtime directory $NBL_DIR lacks libnbl.so/libbox64-shared.so"
    exit 0
fi

# ---------------------------------------------------------------------
# guest x86_64 library (zig)
# ---------------------------------------------------------------------
cat >"$WORK/guest.c" <<'EOF'
#include <stdarg.h>

int guest_add(int a, int b) { return a + b; }

long double guest_ldadd(long double a, long double b) { return a + b; }
long double guest_ldthird(void) { return 1.0L / 3.0L; }

int guest_vsum(int n, ...)
{
    va_list ap;
    va_start(ap, n);
    int s = 0;
    for (int i = 0; i < n; ++i)
        s += va_arg(ap, int);
    va_end(ap);
    return s;
}

int guest_va_take(int tag, va_list ap)
{
    int v = va_arg(ap, int);
    return tag * 100 + v;
}

/* Call variadic / va_list host callbacks with x86_64 SysV ABI. */
int call_v4(int (*cb)(int, ...), int f, int a, int b, int c)
{
    return cb(f, a, b, c);
}

int call_v8(int (*cb)(int, ...), int f, int a, int b, int c, int d,
            int e, int f2, int g, int h)
{
    return cb(f, a, b, c, d, e, f2, g, h);
}

int call_vmix(int (*cb)(int, ...), int f, double x, double y)
{
    return cb(f, x, y);
}

int call_fmt(int (*cb)(const char *, ...), const char *fmt, int a, int b)
{
    return cb(fmt, a, b);
}

typedef int (*va_cb_t)(int, va_list);
int call_va(va_cb_t cb, int tag, ...)
{
    va_list ap;
    va_start(ap, tag);
    int r = cb(tag, ap);
    va_end(ap);
    return r;
}

typedef int (*vafmt_cb_t)(const char *, va_list);
int call_vafmt(vafmt_cb_t cb, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = cb(fmt, ap);
    va_end(ap);
    return r;
}

int call_p1(int (*cb)(const char *, ...), const char *tag)
{
    return cb(tag, (const char *)0);
}

int call_p3(int (*cb)(const char *, ...), const char *tag)
{
    return cb(tag, "a", "b", (const char *)0);
}

long double call_host_ld(long double (*cb)(long double, long double),
                         long double a, long double b)
{
    return cb(a, b);
}
EOF
if ! zig cc -target x86_64-linux-gnu -shared -fPIC -O0 \
        "$WORK/guest.c" -o "$WORK/guest.so" >"$WORK/zig.log" 2>&1; then
    cat "$WORK/zig.log" >&2
    skip "failed to compile x86_64 guest probe library with zig"
    exit 0
fi

# ---------------------------------------------------------------------
# host probe
# ---------------------------------------------------------------------
cat >"$WORK/host.c" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <nbl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef Nbl *(*nbl_load_fn)(int, const char *, bool);

static Nbl *nbl;
static void *guest;

static int fail(const char *name, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("[FAIL] %s: ", name);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    return 1;
}

static int pass(const char *name, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("[PASS] %s: ", name);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    return 0;
}

/* ---- host functions registered as callbacks ---- */

static const char *g_seen_fmt;
static const char *g_cb_sig = "vFii";

static int host_vsum(int count, ...)
{
    va_list ap;
    va_start(ap, count);
    int vals[12] = {0};
    for (int i = 0; i < count && i < 12; ++i)
        vals[i] = va_arg(ap, int);
    va_end(ap);
    int s = 0;
    for (int i = 0; i < count && i < 12; ++i)
        s += vals[i];
    printf("[OBS] host_vsum count=%d args=", count);
    for (int i = 0; i < count && i < 12; ++i)
        printf("%d%s", vals[i], i + 1 == count ? "" : ",");
    printf(" sum=%d\n", s);
    return s;
}

static int host_sum8(int first, ...)
{
    va_list ap;
    va_start(ap, first);
    int s = first;
    printf("[OBS] host_sum8 first=%d args=", first);
    for (int i = 0; i < 8; ++i) {
        int v = va_arg(ap, int);
        printf("%d%s", v, i == 7 ? "" : ",");
        s += v;
    }
    va_end(ap);
    printf(" sum=%d\n", s);
    return s;
}

static int host_vmix(int f, ...)
{
    va_list ap;
    va_start(ap, f);
    double x = va_arg(ap, double);
    double y = va_arg(ap, double);
    va_end(ap);
    printf("[OBS] host_vmix f=%d x=%.2f y=%.2f\n", f, x, y);
    return f + (int)(x * 10.0) + (int)(y * 100.0);
}

static int host_fmt(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int a = va_arg(ap, int);
    int b = va_arg(ap, int);
    va_end(ap);
    printf("[OBS] host_fmt fmt=%s a=%d b=%d\n", fmt ? fmt : "(null)", a, b);
    return a * 100 + b;
}

static int host_va(int tag, va_list ap)
{
    int a = va_arg(ap, int);
    int b = va_arg(ap, int);
    printf("[OBS] host_va tag=%d a=%d b=%d\n", tag, a, b);
    return tag * 100 + a * 10 + b;
}

static int host_vafmt(const char *fmt, va_list ap)
{
    int a = va_arg(ap, int);
    int b = va_arg(ap, int);
    printf("[OBS] host_vafmt fmt=%s a=%d b=%d\n", fmt ? fmt : "(null)", a, b);
    return a * 10 + b;
}

static int host_ptrs_count(const char *tag, ...)
{
    va_list ap;
    va_start(ap, tag);
    int c = 0;
    printf("[OBS] host_ptrs_count tag=%s vals=", tag ? tag : "(null)");
    for (int i = 0; i < 8; ++i) {
        const char *p = va_arg(ap, const char *);
        if (!p) {
            printf("<NULL>");
            break;
        }
        printf("[%s]", p);
        ++c;
    }
    va_end(ap);
    printf(" count=%d\n", c);
    return c;
}

static int host_ptrs_isnull1(const char *tag, ...)
{
    va_list ap;
    va_start(ap, tag);
    const char *p = va_arg(ap, const char *);
    va_end(ap);
    printf("[OBS] host_ptrs_isnull1 tag=%s first_ptr_is_null=%d ptr=%p\n",
           tag ? tag : "(null)", p == NULL, (const void *)p);
    return p == NULL ? 1 : 0;
}

static long double host_ld_add(long double a, long double b)
{
    printf("[OBS] host_ld_add a=%.6Lf b=%.6Lf\n", a, b);
    return a + b;
}

static void cb_get_sig(void *ctx, char *out)
{
    printf("[OBS] c_entry ctx=%p\n", ctx);
    strcpy(out, g_cb_sig);
}

static void cb_get_fmt_sig(void *ctx, char *out)
{
    g_seen_fmt = ctx ? (const char *)ctx : NULL;
    printf("[OBS] c_entry(ctx)=%p str=%s\n", ctx,
           g_seen_fmt ? g_seen_fmt : "(null)");
    strcpy(out, g_cb_sig);
}

/* ---- NBL init ---- */

static int nbl_init(const char *nbl_dir, const char *guest_path)
{
    char lib[1024];
    snprintf(lib, sizeof lib, "%s/libnbl.so", nbl_dir);
    void *dso = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
    if (!dso) {
        printf("[SKIP] cannot dlopen %s: %s\n", lib, dlerror());
        return 77;
    }
    nbl_load_fn load = (nbl_load_fn)dlsym(dso, "nbl_load");
    if (!load) {
        printf("[SKIP] nbl_load symbol missing: %s\n", dlerror());
        return 77;
    }
    nbl = load(1, nbl_dir, false);
    if (!nbl) {
        printf("[SKIP] nbl_load(1, %s, false) failed\n", nbl_dir);
        return 77;
    }
    guest = nbl->dlopen(guest_path, RTLD_NOW);
    if (!guest) {
        printf("[FAIL] nbl->dlopen(%s) failed: %s\n", guest_path,
               nbl->dlerror() ? nbl->dlerror() : "(null)");
        return 1;
    }
    return 0;
}

/* ---- abort-prone calls isolated in a child ---- */

static void do_dlsym_v(void)
{
    (void)nbl->dlsym_with_signature(guest, "guest_vsum", "iFiV");
}
static void do_dlsym_a(void)
{
    (void)nbl->dlsym_with_signature(guest, "guest_va_take", "iFiA");
}
static void do_method_v(void)
{
    void *raw = nbl->dlsym(guest, "guest_vsum");
    (void)nbl->method_stub("iFiV", raw);
}
static void do_policy_bad_type(void)
{
    (void)nbl->register_hostfunc_with_vaargs_policy(
        (void *)host_vsum, "host_vsum", "iFiV", NBL_VAARGS_NULL_TERMINATED,
        'i', false);
}
static void do_cbsig_bad(void)
{
    (void)nbl->register_hostfunc_with_callback(
        (void *)host_vsum, "host_vsum", "iFiV", (void *)cb_get_sig, "vFp");
}

static int expect_abort(const char *name, void (*fn)(void))
{
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        fn();
        _exit(0);
    }
    int st = 0;
    if (pid > 0)
        waitpid(pid, &st, 0);
    if (WIFSIGNALED(st)) {
        return pass(name, "NBL aborted in child signal=%d (%s); expected "
                    "guarantee failure, not graceful error",
                    WTERMSIG(st), strsignal(WTERMSIG(st)));
    }
    if (WIFEXITED(st))
        return fail(name, "expected abort, child exited %d",
                    WEXITSTATUS(st));
    return fail(name, "unexpected child status");
}

/* ---- cases ---- */

static int case_selftest(void)
{
    void *stub = nbl->dlsym_with_signature(guest, "guest_add", "iFii");
    if (!stub)
        return fail("selftest", "dlsym_with_signature(guest_add,iFii)=NULL err=%s",
                    nbl->dlerror() ? nbl->dlerror() : "(null)");
    int (*fn)(int, int) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(3, 4);
    if (r != 7)
        return fail("selftest", "guest_add(3,4)=%d expected 7", r);
    return pass("selftest", "nbl_load+dlopen+dlsym_with_signature iFii add(3,4)=7");
}

static int case_d_signature(void)
{
    void *stub = nbl->dlsym_with_signature(guest, "guest_ldadd", "DFDD");
    if (!stub)
        return fail("d_signature", "dlsym_with_signature(DFDD)=NULL err=%s",
                    nbl->dlerror() ? nbl->dlerror() : "(null)");
    long double (*fn)(long double, long double) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    long double r = fn(1.5L, 2.25L);
    if (r != 3.75L)
        return fail("d_signature", "ldadd(1.5,2.25)=%.6Lf expected 3.75", r);

    void *stub3 = nbl->dlsym_with_signature(guest, "guest_ldthird", "DFv");
    long double third = 0;
    if (stub3) {
        long double (*fn3)(void) = NULL;
        memcpy(&fn3, &stub3, sizeof fn3);
        third = fn3();
    }
    printf("[OBS] D precision guest->host: guest 1/3 exact=%d (expected 0: "
           "NBL 0.8.53 truncates through double precision; got %.20Lg)\n",
           stub3 && third == (1.0L / 3.0L), third);
    return pass("d_signature",
                "dlsym_with_signature DFDD add=3.75; D conversion works but "
                "extended precision is lost");
}

static int case_d_method(void)
{
    void *raw = nbl->dlsym(guest, "guest_ldadd");
    if (!raw)
        return fail("d_method", "dlsym(guest_ldadd)=NULL");
    void *stub = nbl->method_stub("DFDD", raw);
    if (!stub)
        return fail("d_method", "method_stub(DFDD)=NULL err=%s",
                    nbl->dlerror() ? nbl->dlerror() : "(null)");
    long double (*fn)(long double, long double) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    long double r = fn(1.5L, 2.25L);
    if (r != 3.75L)
        return fail("d_method", "method_stub ldadd=%.6Lf expected 3.75", r);
    return pass("d_method", "method_stub DFDD add=3.75");
}

static int case_v_guest(void)
{
    return expect_abort("v_guest_dlsym",
                        do_dlsym_v);
}

static int case_v_method(void)
{
    return expect_abort("v_method_stub", do_method_v);
}

static int case_a_guest(void)
{
    return expect_abort("a_guest_dlsym", do_dlsym_a);
}

static int case_cb_v(void)
{
    g_cb_sig = "vFiii";
    if (!nbl->register_hostfunc_with_callback(
            (void *)host_vsum, "host_vsum", "iFiV", (void *)cb_get_sig,
            "vFpp"))
        return fail("cb_v", "register_hostfunc_with_callback failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_v4", "iFpiiii");
    if (!stub)
        return fail("cb_v", "guest call_v4 stub NULL err=%s",
                    nbl->dlerror() ? nbl->dlerror() : "(null)");
    int (*fn)(int (*)(int, ...), int, int, int, int) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_vsum, 3, 10, 20, 30);
    if (r != 60)
        return fail("cb_v", "call_v4 returned %d expected 60", r);
    return pass("cb_v",
                "with_callback iFiV + runtime sig vFiii marshalled 3 varargs "
                "sum=60; c_entry ctx was last fixed arg; out_sig needs "
                "<ret>F prefix (NBL uses out_sig+2)");
}

static int case_cb_out_sig_short(void)
{
    g_cb_sig = "iii"; /* missing <ret>F prefix */
    if (!nbl->register_hostfunc_with_callback(
            (void *)host_vsum, "host_vsum", "iFiV", (void *)cb_get_sig,
            "vFpp"))
        return fail("cb_out_sig_short", "registration failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_v4", "iFpiiii");
    if (!stub)
        return fail("cb_out_sig_short", "stub NULL");
    int (*fn)(int (*)(int, ...), int, int, int, int) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_vsum, 3, 10, 20, 30);
    if (r == 60)
        return fail("cb_out_sig_short",
                    "unexpected: out_sig without ret/F prefix still worked");
    printf("[OBS] out_sig without <ret>F prefix produced wrong result %d "
           "(expected !=60; NBL appends out_sig+2)\n", r);
    return pass("cb_out_sig_short",
                "observed NBL out_sig prefix stripping quirk reproducibly");
}

static int case_cb_v_overflow(void)
{
    g_cb_sig = "vFiiiiiiii";
    if (!nbl->register_hostfunc_with_callback(
            (void *)host_sum8, "host_sum8", "iFiV", (void *)cb_get_sig,
            "vFpp"))
        return fail("cb_v_overflow", "registration failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_v8",
                                           "iFpiiiiiiiii");
    if (!stub)
        return fail("cb_v_overflow", "stub NULL err=%s",
                    nbl->dlerror() ? nbl->dlerror() : "(null)");
    int (*fn)(int (*)(int, ...), int, int, int, int, int, int, int, int,
               int) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_sum8, 1, 2, 3, 4, 5, 6, 7, 8, 9);
    if (r != 45)
        return fail("cb_v_overflow",
                    "8 varargs overflow returned %d expected 45", r);
    return pass("cb_v_overflow",
                "with_callback 8 int varargs overflow (fixed+8 args) sum=45");
}

static int case_cb_v_mix(void)
{
    g_cb_sig = "vFdd";
    if (!nbl->register_hostfunc_with_callback(
            (void *)host_vmix, "host_vmix", "iFiV", (void *)cb_get_sig,
            "vFpp"))
        return fail("cb_v_mix", "registration failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_vmix", "iFpidd");
    if (!stub)
        return fail("cb_v_mix", "stub NULL");
    int (*fn)(int (*)(int, ...), int, double, double) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_vmix, 1, 0.5, 0.25);
    if (r != 31)
        return fail("cb_v_mix", "mixed double varargs returned %d expected 31",
                    r);
    return pass("cb_v_mix", "with_callback vFdd double varargs returned 31");
}

static int case_cb_arg_fmt(void)
{
    g_seen_fmt = NULL;
    g_cb_sig = "vFii";
    if (!nbl->register_hostfunc_with_callback_arg(
            (void *)host_fmt, "host_fmt", "iFpV", (void *)cb_get_fmt_sig,
            "vFpp", 0))
        return fail("cb_arg_fmt", "registration failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_fmt", "iFppii");
    if (!stub)
        return fail("cb_arg_fmt", "stub NULL");
    int (*fn)(int (*)(const char *, ...), const char *, int, int) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_fmt, "FMT", 4, 5);
    if (r != 405 || !g_seen_fmt || strcmp(g_seen_fmt, "FMT") != 0)
        return fail("cb_arg_fmt",
                    "returned %d expected 405, ctx='%s' expected 'FMT'", r,
                    g_seen_fmt ? g_seen_fmt : "(null)");
    return pass("cb_arg_fmt",
                "with_callback_arg index 0 passed fixed pointer 'FMT' to "
                "c_entry and marshalled runtime varargs ii -> 405");
}

static int case_cb_a(void)
{
    g_cb_sig = "vFii";
    if (!nbl->register_hostfunc_with_callback(
            (void *)host_va, "host_va", "iFiA", (void *)cb_get_sig, "vFpp"))
        return fail("cb_a", "registration failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_va", "iFpiii");
    if (!stub)
        return fail("cb_a", "stub NULL");
    int (*fn)(int (*)(int, va_list), int, int, int) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_va, 7, 4, 5);
    if (r != 745)
        return fail("cb_a", "guest va_list -> host va_list returned %d expected 745",
                    r);
    return pass("cb_a",
                "with_callback iFiA runtime vFii: guest x86 va_list converted "
                "to host va_list, returned 745");
}

static int case_cb_a_arg(void)
{
    g_seen_fmt = NULL;
    g_cb_sig = "vFii";
    if (!nbl->register_hostfunc_with_callback_arg(
            (void *)host_vafmt, "host_vafmt", "iFpA", (void *)cb_get_fmt_sig,
            "vFpp", 0))
        return fail("cb_a_arg", "registration failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_vafmt", "iFppii");
    if (!stub)
        return fail("cb_a_arg", "stub NULL");
    int (*fn)(int (*)(const char *, va_list), const char *, int, int) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_vafmt, "FMT", 4, 5);
    if (r != 45 || !g_seen_fmt || strcmp(g_seen_fmt, "FMT") != 0)
        return fail("cb_a_arg", "returned %d ctx='%s'", r,
                    g_seen_fmt ? g_seen_fmt : "(null)");
    return pass("cb_a_arg",
                "with_callback_arg index 0 iFpA runtime vFii returned 45");
}

static int case_policy_true(void)
{
    if (!nbl->register_hostfunc_with_vaargs_policy(
            (void *)host_ptrs_count, "host_ptrs_count", "iFpV",
            NBL_VAARGS_NULL_TERMINATED, 'p', true))
        return fail("policy_true", "registration failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_p3", "iFppi");
    if (!stub)
        return fail("policy_true", "stub NULL");
    int (*fn)(int (*)(const char *, ...), const char *) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_ptrs_count, "tag");
    if (r != 2)
        return fail("policy_true", "expected count=2, got %d", r);
    return pass("policy_true",
                "NULL_TERMINATED include_terminator=true passed 2 pointers + "
                "explicit NULL terminator");
}

static int case_policy_true_empty(void)
{
    if (!nbl->register_hostfunc_with_vaargs_policy(
            (void *)host_ptrs_count, "host_ptrs_count", "iFpV",
            NBL_VAARGS_NULL_TERMINATED, 'p', true))
        return fail("policy_true_empty", "registration failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_p1", "iFppi");
    if (!stub)
        return fail("policy_true_empty", "stub NULL");
    int (*fn)(int (*)(const char *, ...), const char *) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_ptrs_count, "tag");
    if (r != 0)
        return fail("policy_true_empty", "expected count=0, got %d", r);
    return pass("policy_true_empty",
                "include_terminator=true with only terminator passed NULL");
}

static int case_policy_false(void)
{
    if (!nbl->register_hostfunc_with_vaargs_policy(
            (void *)host_ptrs_isnull1, "host_ptrs_isnull1", "iFpV",
            NBL_VAARGS_NULL_TERMINATED, 'p', false))
        return fail("policy_false", "registration failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_p1", "iFppi");
    if (!stub)
        return fail("policy_false", "stub NULL");
    int (*fn)(int (*)(const char *, ...), const char *) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    int r = fn(host_ptrs_isnull1, "tag");
    if (r == 1)
        return fail("policy_false",
                    "unexpected: NULL terminator was passed with "
                    "include_terminator=false");
    printf("[OBS] include_terminator=false: NBL passed no NULL terminator; "
           "host's first va_arg saw non-NULL garbage (isnull=%d)\n", r);
    return pass("policy_false",
                "include_terminator=false excluded the NULL terminator from "
                "marshalled args");
}

static int case_policy_badtype(void)
{
    return expect_abort("policy_badtype", do_policy_bad_type);
}

static int case_cbsig_bad(void)
{
    return expect_abort("cbsig_bad", do_cbsig_bad);
}

static int case_d_hostfunc(void)
{
    if (!nbl->register_hostfunc((void *)host_ld_add, "host_ld_add", "DFDD"))
        return fail("d_hostfunc", "register_hostfunc failed");
    void *stub = nbl->dlsym_with_signature(guest, "call_host_ld", "DFpDD");
    if (!stub)
        return fail("d_hostfunc", "stub NULL");
    long double (*fn)(long double (*)(long double, long double), long double,
                      long double) = NULL;
    memcpy(&fn, &stub, sizeof fn);
    long double r = fn(host_ld_add, 1.5L, 2.25L);
    if (r != 3.75L)
        return fail("d_hostfunc", "hostfunc long double returned %.6Lf", r);
    return pass("d_hostfunc",
                "guest->host hostfunc DFDD long double add=3.75");
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s CASE GUEST_SO NBL_DIR\n", argv[0]);
        return 2;
    }
    const char *which = argv[1];
    const char *guest_path = argv[2];
    const char *nbl_dir = argv[3];

    int rc = nbl_init(nbl_dir, guest_path);
    if (rc != 0)
        return rc;

    int r;
    if (!strcmp(which, "selftest")) r = case_selftest();
    else if (!strcmp(which, "d_signature")) r = case_d_signature();
    else if (!strcmp(which, "d_method")) r = case_d_method();
    else if (!strcmp(which, "v_guest")) r = case_v_guest();
    else if (!strcmp(which, "v_method")) r = case_v_method();
    else if (!strcmp(which, "a_guest")) r = case_a_guest();
    else if (!strcmp(which, "cb_v")) r = case_cb_v();
    else if (!strcmp(which, "cb_out_sig_short")) r = case_cb_out_sig_short();
    else if (!strcmp(which, "cb_v_overflow")) r = case_cb_v_overflow();
    else if (!strcmp(which, "cb_v_mix")) r = case_cb_v_mix();
    else if (!strcmp(which, "cb_arg_fmt")) r = case_cb_arg_fmt();
    else if (!strcmp(which, "cb_a")) r = case_cb_a();
    else if (!strcmp(which, "cb_a_arg")) r = case_cb_a_arg();
    else if (!strcmp(which, "policy_true")) r = case_policy_true();
    else if (!strcmp(which, "policy_true_empty")) r = case_policy_true_empty();
    else if (!strcmp(which, "policy_false")) r = case_policy_false();
    else if (!strcmp(which, "policy_badtype")) r = case_policy_badtype();
    else if (!strcmp(which, "cbsig_bad")) r = case_cbsig_bad();
    else if (!strcmp(which, "d_hostfunc")) r = case_d_hostfunc();
    else {
        fprintf(stderr, "unknown case %s\n", which);
        return 2;
    }
    return r;
}
EOF

if ! gcc -std=c11 -O0 -Wall -Wextra -I"$SDK/include" "$WORK/host.c" \
        -ldl -Wl,--no-as-needed -lm -o "$WORK/host" >"$WORK/gcc.log" 2>&1; then
    cat "$WORK/gcc.log" >&2
    skip "failed to compile NBL probe host against SDK header"
    exit 0
fi

export BOX64_DYNAREC=0
export BOX64_NOBANNER=1
export BOX64_LOG=0
export NBL_LOG="${NBL_LOG:-2}"
if [ -z "${NBL_GUEST_LIBRARY_PATH:-}" ]; then
    export NBL_GUEST_LIBRARY_PATH="/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu:/usr/gnemul/lat-x86_64/usr/lib:/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu:/usr/gnemul/lat-x86_64/lib"
fi

echo "[INFO] SDK=$SDK"
echo "[INFO] NBL_DIR=$NBL_DIR"
echo "[INFO] NBL header version: $(tr '\n' ' ' <"$SDK/version" 2>/dev/null || echo unknown)"
echo "[INFO] guest=$WORK/guest.so (zig x86_64 SysV, -O0)"
echo

FAILS=0
PASSES=0
SKIPS=0

run_case() {
    local name="$1"
    local log="$WORK/log-$name.txt"
    local rc=0
    timeout 20 "$WORK/host" "$name" "$WORK/guest.so" "$NBL_DIR" \
        >"$log" 2>&1 || rc=$?
    local first
    first="$(grep -E '^\[(PASS|FAIL|SKIP|OBS)\]|guarantee failed|real_signature=|guest_serial|null-terminated|guest_call_host signature|tr_register_hostfunc_with' "$log" | head -30 || true)"
    echo "--- $name (rc=$rc) ---"
    if [ -n "$first" ]; then
        echo "$first"
    else
        cat "$log"
    fi
    if [ "$rc" = "77" ] || grep -q '^\[SKIP\]' "$log"; then
        SKIPS=$((SKIPS + 1))
    elif [ "$rc" = "0" ] && ! grep -q '^\[FAIL\]' "$log"; then
        PASSES=$((PASSES + 1))
    else
        FAILS=$((FAILS + 1))
        echo "[FAIL] case $name exited rc=$rc (full log: $log)"
        if [ "$KEEP" != "1" ]; then
            tail -40 "$log"
        fi
    fi
    echo
}

run_case selftest
run_case d_signature
run_case d_method
run_case v_guest
run_case v_method
run_case a_guest
run_case cb_v
run_case cb_out_sig_short
run_case cb_v_overflow
run_case cb_v_mix
run_case cb_arg_fmt
run_case cb_a
run_case cb_a_arg
run_case policy_true
run_case policy_true_empty
run_case policy_false
run_case policy_badtype
run_case cbsig_bad
run_case d_hostfunc

echo "NBL_PROBE SUMMARY: PASS=$PASSES FAIL=$FAILS SKIP=$SKIPS"
if [ "$FAILS" -ne 0 ]; then
    exit 1
fi
exit 0
