/*
 * Task 4.10 stress/regression fixture: nested guest->host->guest state
 * save/restore and context/generation validation for the real embedded engine.
 *
 * Coordinated with tests/unit/bridge/test_callback.c (4.9 red probe owns
 * FS/GS re-entry).  This fixture adds black-box coverage for:
 *   - FS/GS segment base save/restore across nested weft_engine_call;
 *   - TLS resize during nested call: the inner dlopen adds a >64KiB TLS image,
 *     resizeTLSData replaces and frees the old tlsdata block, and the outer
 *     FS base must be migrated to the live new block while its __thread data
 *     is preserved;
 *   - top-level segment modifications persist across separate engine calls
 *     (save/restore extended policy is only for nested depth > 0);
 *   - critical_section/deferred-signal queue isolation: inner deferred
 *     signals cannot overwrite outer pending/siginfo/count/processing state
 *     and are discarded with the outer snapshot restored verbatim;
 *   - engine cleanup/re-init uses a fresh context/generation and can re-enter
 *     guest code without stale-emulator pollution.
 *
 * The test dlopen()s libweft-engine.so (RTLD_LOCAL), compiles guest fixtures
 * with zig, and uses the engine's narrow test-only diagnostic multiplexer
 * weft_engine_test_state() (defined in libweft/weft_engine.c, not part of the
 * public header) to observe/inject deferred state without depending on host
 * signal timing.
 */
#define _GNU_SOURCE 1
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "weft_engine.h"

#ifndef WEFT_TEST_SKIP_RETURN_CODE
#define WEFT_TEST_SKIP_RETURN_CODE 77
#endif

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) {                                                        \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #cond);                                                \
        }                                                                  \
    } while (0)

#define CHECK_RC(expr, expected)                                           \
    do {                                                                   \
        int _rc = (expr);                                                  \
        if (_rc == (expected)) {                                           \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s = %d, expected %d\n", __FILE__, \
                    __LINE__, #expr, _rc, (expected));                     \
        }                                                                  \
    } while (0)

/* Test-only diagnostic multiplexer implemented hidden in weft_engine.c and
 * resolved from the loaded engine's ELF symbol table (never a public export). */
#define TEST_STATE_HIDDEN_SYMBOL "libweft_internal_test_state"
#define TS_QUERY 0
#define TS_SET_CRITICAL 1
#define TS_DEFER 2
#define TS_CLEAR_SIGNALS 3
#define TS_SET_PROCESSING 4

#define TF_CRITICAL 1
#define TF_PROCESSING 2
#define TF_COUNT 3
#define TF_PENDING 4
#define TF_SI_SIGNO 5
#define TF_SI_CODE 6
#define TF_SI_PID 7
#define TF_FS_BASE 8
#define TF_GS_BASE 9
#define TF_TLSDATA_PTR 10
#define TF_TLSDATA_DATA 11
#define TF_TLSDATA_TLSSIZE 12

#define TEST_SIG 10
#define TEST_OUTER_CODE 0x111
#define TEST_INNER_CODE 0x222

typedef long long (*test_state_fn)(weft_engine *e, int op, int a, int b);

typedef struct stress_engine_api {
    void *lib;
    int (*init)(const weft_engine_config *, weft_engine **);
    void (*cleanup)(weft_engine *);
    void *(*dlopen)(weft_engine *, const char *, int);
    void *(*dlsym)(weft_engine *, void *, const char *);
    int (*dlclose)(weft_engine *, void *);
    const char *(*dlerror)(weft_engine *);
    int (*call)(weft_engine *, void *, weft_guest_regs *);
    void *(*make_bridge)(weft_engine *, const void *, const char *, uint32_t);
    test_state_fn test_state;
} stress_engine_api;

static stress_engine_api g_api;
static weft_engine *g_e = NULL;
static void *g_inner_bases = NULL;
static void *g_inner_tls = NULL;
static void *g_inner_signal = NULL;
static uintptr_t g_tls_before = 0;

static long long tq(int field, int index)
{
    return g_api.test_state(g_e, TS_QUERY, field, index);
}

static int call_guest_ptr(void *fn, void *ptr, int *out_rax)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = (uint64_t)(uintptr_t)ptr;
    r.rflags = 0x202;
    int rc = g_api.call(g_e, fn, &r);
    if (out_rax != NULL)
        *out_rax = (int)r.rax;
    return rc;
}

static int call_guest_u64(void *fn, uint64_t a, int *out_rax)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rdi = a;
    r.rflags = 0x202;
    int rc = g_api.call(g_e, fn, &r);
    if (out_rax != NULL)
        *out_rax = (int)r.rax;
    return rc;
}

static int call_guest_void(void *fn, int *out_rax)
{
    weft_guest_regs r;
    memset(&r, 0, sizeof(r));
    r.rflags = 0x202;
    int rc = g_api.call(g_e, fn, &r);
    if (out_rax != NULL)
        *out_rax = (int)r.rax;
    return rc;
}

/* ---- host callbacks (all iFi so the engine scalar whitelist applies) ---- */

static int cb_reenter_bases(int x)
{
    (void)x;
    int out = -1;
    if (!g_inner_bases ||
        call_guest_void(g_inner_bases, &out) != WEFT_OK)
        return -100;
    return out;
}

static int cb_reenter_tls(int x)
{
    (void)x;
    int out = -1;
    int irc = g_inner_tls ? call_guest_void(g_inner_tls, &out) : -999;
    if (irc != WEFT_OK || out != 0) {
        fprintf(stderr,
                "DEBUG cb_reenter_tls: inner rc=%d out=%d err=%s\n", irc, out,
                g_api.dlerror ? g_api.dlerror(g_e) : "?");
        return irc != WEFT_OK ? -100 : -200 + out;
    }
    /* Migration policy: after an inner TLS resize the outer FS base must
     * point at the live new tlsdata data area (not the freed old block). */
    long long fs = tq(TF_FS_BASE, 0);
    long long data = tq(TF_TLSDATA_DATA, 0);
    if (data == 0 || fs != data) {
        fprintf(stderr,
                "DEBUG cb_reenter_tls: fs=0x%llx data=0x%llx before=0x%lx\n",
                (unsigned long long)fs, (unsigned long long)data,
                (unsigned long)g_tls_before);
        return -300;
    }
    if ((uintptr_t)data == g_tls_before) {
        fprintf(stderr,
                "DEBUG cb_reenter_tls: TLS block did not change (data=0x%llx "
                "size=%lld)\n",
                (unsigned long long)data, tq(TF_TLSDATA_TLSSIZE, 0));
        return -301; /* resize must actually have happened */
    }
    return 0;
}

static int cb_signal_inner(int x);

static int cb_signal_outer(int x)
{
    (void)x;
    if (tq(TF_CRITICAL, 0) != 2 || tq(TF_PROCESSING, 0) != 1 ||
        tq(TF_COUNT, 0) != 1 || tq(TF_PENDING, TEST_SIG) != 1 ||
        tq(TF_SI_SIGNO, TEST_SIG) != TEST_SIG ||
        tq(TF_SI_CODE, TEST_SIG) != TEST_OUTER_CODE) {
        fprintf(stderr,
                "DEBUG outer pre: crit=%lld proc=%lld cnt=%lld pend=%lld "
                "signo=%lld code=%lld\n",
                tq(TF_CRITICAL, 0), tq(TF_PROCESSING, 0), tq(TF_COUNT, 0),
                tq(TF_PENDING, TEST_SIG), tq(TF_SI_SIGNO, TEST_SIG),
                tq(TF_SI_CODE, TEST_SIG));
        return -1;
    }
    int out = -1;
    int irc = g_inner_signal
                  ? call_guest_ptr(g_inner_signal,
                                   (void *)&cb_signal_inner, &out)
                  : -999;
    if (irc != WEFT_OK) {
        fprintf(stderr, "DEBUG outer inner call rc=%d out=%d err=%s\n", irc,
                out, g_api.dlerror ? g_api.dlerror(g_e) : "?");
        return -2;
    }
    if (out != 0) {
        fprintf(stderr, "DEBUG outer inner out=%d\n", out);
        return -20 + out;
    }
    /* Inner modified critical_section/processing and deferred the same signal
     * number with a different siginfo; outer snapshot must be verbatim. */
    if (tq(TF_CRITICAL, 0) != 2 || tq(TF_PROCESSING, 0) != 1 ||
        tq(TF_COUNT, 0) != 1 || tq(TF_PENDING, TEST_SIG) != 1 ||
        tq(TF_SI_SIGNO, TEST_SIG) != TEST_SIG ||
        tq(TF_SI_CODE, TEST_SIG) != TEST_OUTER_CODE ||
        tq(TF_SI_PID, TEST_SIG) != 0x12340000 + TEST_SIG) {
        fprintf(stderr,
                "DEBUG outer post: crit=%lld proc=%lld cnt=%lld pend=%lld "
                "signo=%lld code=%lld pid=%lld\n",
                tq(TF_CRITICAL, 0), tq(TF_PROCESSING, 0), tq(TF_COUNT, 0),
                tq(TF_PENDING, TEST_SIG), tq(TF_SI_SIGNO, TEST_SIG),
                tq(TF_SI_CODE, TEST_SIG), tq(TF_SI_PID, TEST_SIG));
        return -3;
    }
    return 0;
}

static int cb_signal_inner(int x)
{
    (void)x;
    /* Inner starts with an isolated queue and processing=0, while outer
     * critical depth remains in force. */
    if (tq(TF_PROCESSING, 0) != 0 || tq(TF_COUNT, 0) != 0 ||
        tq(TF_PENDING, TEST_SIG) != 0 || tq(TF_CRITICAL, 0) != 2) {
        fprintf(stderr,
                "DEBUG inner pre: crit=%lld proc=%lld cnt=%lld pend=%lld\n",
                tq(TF_CRITICAL, 0), tq(TF_PROCESSING, 0), tq(TF_COUNT, 0),
                tq(TF_PENDING, TEST_SIG));
        return -1;
    }
    g_api.test_state(g_e, TS_SET_CRITICAL, 7, 0);
    g_api.test_state(g_e, TS_SET_PROCESSING, 1, 0);
    long long d = g_api.test_state(g_e, TS_DEFER, TEST_SIG, TEST_INNER_CODE);
    if (d != 1) {
        fprintf(stderr, "DEBUG inner defer=%lld\n", d);
        return -2;
    }
    if (tq(TF_COUNT, 0) != 1 || tq(TF_PENDING, TEST_SIG) != 1 ||
        tq(TF_SI_CODE, TEST_SIG) != TEST_INNER_CODE) {
        fprintf(stderr, "DEBUG inner post: cnt=%lld pend=%lld code=%lld\n",
                tq(TF_COUNT, 0), tq(TF_PENDING, TEST_SIG),
                tq(TF_SI_CODE, TEST_SIG));
        return -3;
    }
    return 0;
}

/* ---- guest fixture sources -------------------------------------------- */

static const char *g_guest_src =
    "#include <stdint.h>\n"
    "#define HELPER_SO \"%s\"\n"
    "static long raw_arch_prctl(long code, unsigned long addr) {\n"
    "    long ret;\n"
    "    __asm__ volatile(\"syscall\" : \"=a\"(ret) : \"a\"(158L), \"D\"(code), \"S\"(addr) : \"rcx\", \"r11\", \"memory\");\n"
    "    return ret;\n"
    "}\n"
    "extern void *dlopen(const char *, int);\n"
    "extern void *dlsym(void *, const char *);\n"
    "static unsigned char fs_alt[4096] __attribute__((aligned(16)));\n"
    "static unsigned char gs_alt[4096] __attribute__((aligned(16)));\n"
    "static unsigned char top_fs_alt[4096] __attribute__((aligned(16)));\n"
    "static volatile __thread int outer_tls_marker = 0x1234;\n"
    "int guest_reenter_corrupt_bases(void) {\n"
    "    unsigned long fs_alt_a = (unsigned long)(uintptr_t)(fs_alt + 1024);\n"
    "    unsigned long gs_alt_a = (unsigned long)(uintptr_t)(gs_alt + 1024);\n"
    "    if (raw_arch_prctl(0x1002, fs_alt_a) != 0) return -1;\n"
    "    if (raw_arch_prctl(0x1001, gs_alt_a) != 0) return -2;\n"
    "    *(volatile unsigned long *)(uintptr_t)fs_alt_a = 0x5a5a;\n"
    "    return 0;\n"
    "}\n"
    "int guest_reenter_outer_bases(int (*cb)(int)) {\n"
    "    unsigned long before_fs = 0, before_gs = 0;\n"
    "    unsigned long after_fs = 0, after_gs = 0;\n"
    "    int r;\n"
    "    if (raw_arch_prctl(0x1003, (unsigned long)(uintptr_t)&before_fs) != 0) return -10;\n"
    "    if (raw_arch_prctl(0x1004, (unsigned long)(uintptr_t)&before_gs) != 0) return -11;\n"
    "    r = cb(0);\n"
    "    if (r != 0) {\n"
    "        raw_arch_prctl(0x1002, before_fs);\n"
    "        raw_arch_prctl(0x1001, before_gs);\n"
    "        return -20 + r;\n"
    "    }\n"
    "    if (raw_arch_prctl(0x1003, (unsigned long)(uintptr_t)&after_fs) != 0) return -12;\n"
    "    if (raw_arch_prctl(0x1004, (unsigned long)(uintptr_t)&after_gs) != 0) return -13;\n"
    "    raw_arch_prctl(0x1002, before_fs);\n"
    "    raw_arch_prctl(0x1001, before_gs);\n"
    "    if (after_fs != before_fs || after_gs != before_gs) return 1;\n"
    "    return 0;\n"
    "}\n"
    "int guest_set_fs_alt(void) {\n"
    "    return (int)raw_arch_prctl(0x1002, (unsigned long)(uintptr_t)(top_fs_alt + 1024));\n"
    "}\n"
    "int guest_set_fs(unsigned long addr) {\n"
    "    return (int)raw_arch_prctl(0x1002, addr);\n"
    "}\n"
    "int guest_tls_inner(void) {\n"
    "    void *h = dlopen(HELPER_SO, 2);\n"
    "    if (!h) return -1;\n"
    "    int (*fn)(int) = (int (*)(int))dlsym(h, \"helper_tls_set\");\n"
    "    if (!fn) return -2;\n"
    "    int r = fn(0x77);\n"
    "    if (r != 0x77) return -3;\n"
    "    return 0;\n"
    "}\n"
    "int guest_tls_outer(int (*cb)(int)) {\n"
    "    unsigned long before_fs = 0, after_fs = 0;\n"
    "    int r;\n"
    "    outer_tls_marker = 0x5a5a;\n"
    "    if (raw_arch_prctl(0x1003, (unsigned long)(uintptr_t)&before_fs) != 0) return -10;\n"
    "    r = cb(0);\n"
    "    if (r != 0) return -20 + r;\n"
    "    if (raw_arch_prctl(0x1003, (unsigned long)(uintptr_t)&after_fs) != 0) return -11;\n"
    "    if (outer_tls_marker != 0x5a5a) return -12;\n"
    "    if (after_fs == before_fs || after_fs == 0) return -13;\n"
    "    return 0;\n"
    "}\n"
    "int guest_signal_outer(int (*cb)(int)) { return cb(0); }\n"
    "int guest_signal_inner(int (*cb)(int)) { return cb(0); }\n";

static const char *g_helper_src =
    "volatile __thread unsigned char helper_tls[131072];\n"
    "int helper_tls_set(int v) {\n"
    "    unsigned idx = (unsigned)v & 131071u;\n"
    "    helper_tls[idx] = (unsigned char)v;\n"
    "    return helper_tls[idx];\n"
    "}\n";

static char g_tmpdir[PATH_MAX];
static char g_guest_c[PATH_MAX];
static char g_guest_so[PATH_MAX];
static char g_helper_c[PATH_MAX];
static char g_helper_so[PATH_MAX];
static int g_cleanup_registered = 0;

static void cleanup_tmp(void)
{
    if (g_guest_c[0]) unlink(g_guest_c);
    if (g_guest_so[0]) unlink(g_guest_so);
    if (g_helper_c[0]) unlink(g_helper_c);
    if (g_helper_so[0]) unlink(g_helper_so);
    if (g_tmpdir[0]) rmdir(g_tmpdir);
    g_guest_c[0] = g_guest_so[0] = '\0';
    g_helper_c[0] = g_helper_so[0] = '\0';
    g_tmpdir[0] = '\0';
}

static void cleanup_signal(int sig)
{
    cleanup_tmp();
    signal(sig, SIG_DFL);
    raise(sig);
}

static int build_guests(void)
{
    const char *base = getenv("TMPDIR");
    char tmpl[PATH_MAX];
    char cmd[PATH_MAX * 4];
    FILE *fp;
    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    snprintf(tmpl, sizeof(tmpl), "%s/weft-reent-XXXXXX", base);
    if (mkdtemp(tmpl) == NULL) {
        fprintf(stderr, "FAIL stress.abi.reentrant: mkdtemp failed: %s\n",
                strerror(errno));
        return -1;
    }
    snprintf(g_tmpdir, sizeof(g_tmpdir), "%s", tmpl);
    snprintf(g_guest_c, sizeof(g_guest_c), "%s/guest.c", g_tmpdir);
    snprintf(g_guest_so, sizeof(g_guest_so), "%s/guest.so", g_tmpdir);
    snprintf(g_helper_c, sizeof(g_helper_c), "%s/helper.c", g_tmpdir);
    snprintf(g_helper_so, sizeof(g_helper_so), "%s/helper.so", g_tmpdir);
    if (!g_cleanup_registered) {
        atexit(cleanup_tmp);
        signal(SIGINT, cleanup_signal);
        signal(SIGTERM, cleanup_signal);
        signal(SIGABRT, cleanup_signal);
        g_cleanup_registered = 1;
    }
    fp = fopen(g_guest_c, "w");
    if (fp == NULL) {
        fprintf(stderr, "FAIL stress.abi.reentrant: create guest.c: %s\n",
                strerror(errno));
        return -1;
    }
    fprintf(fp, g_guest_src, g_helper_so);
    fclose(fp);
    fp = fopen(g_helper_c, "w");
    if (fp == NULL) {
        fprintf(stderr, "FAIL stress.abi.reentrant: create helper.c: %s\n",
                strerror(errno));
        return -1;
    }
    fputs(g_helper_src, fp);
    fclose(fp);
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 "
             "-fno-optimize-sibling-calls -o '%s' '%s'",
             g_helper_so, g_helper_c);
    if (system(cmd) != 0) {
        fprintf(stderr, "FAIL stress.abi.reentrant: helper compile failed\n");
        return -1;
    }
    snprintf(cmd, sizeof(cmd),
             "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 "
             "-fno-optimize-sibling-calls -o '%s' '%s'",
             g_guest_so, g_guest_c);
    if (system(cmd) != 0) {
        fprintf(stderr, "FAIL stress.abi.reentrant: guest compile failed\n");
        return -1;
    }
    return 0;
}

/* Resolve the hidden diagnostic hook without adding a dynamic export to
 * libweft-engine.so: dladdr gives the loaded image base/path, then the file's
 * SHT_SYMTAB entry supplies the hidden function's link-time st_value. */
static test_state_fn lookup_hidden_state_hook(void *exported_symbol)
{
    Dl_info info;
    int fd;
    struct stat st;
    const unsigned char *map;
    const Elf64_Ehdr *eh;
    const Elf64_Shdr *sh;
    const Elf64_Sym *symtab = NULL;
    const char *strtab = NULL;
    size_t sym_count = 0;
    test_state_fn fn = NULL;

    if (!dladdr(exported_symbol, &info) || info.dli_fname == NULL ||
        info.dli_fbase == NULL)
        return NULL;
    fd = open(info.dli_fname, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        close(fd);
        return NULL;
    }
    map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return NULL;
    eh = (const Elf64_Ehdr *)map;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_shoff == 0 || eh->e_shentsize != sizeof(Elf64_Shdr) ||
        eh->e_shoff > (uint64_t)st.st_size ||
        (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) >
            (uint64_t)st.st_size - eh->e_shoff) {
        munmap((void *)map, (size_t)st.st_size);
        return NULL;
    }
    sh = (const Elf64_Shdr *)(map + eh->e_shoff);
    for (unsigned i = 0; i < eh->e_shnum; ++i) {
        if (sh[i].sh_type != SHT_SYMTAB || sh[i].sh_link >= eh->e_shnum ||
            sh[i].sh_offset > (uint64_t)st.st_size ||
            sh[i].sh_size > (uint64_t)st.st_size - sh[i].sh_offset)
            continue;
        const Elf64_Shdr *strsh = &sh[sh[i].sh_link];
        if (strsh->sh_offset > (uint64_t)st.st_size ||
            strsh->sh_size > (uint64_t)st.st_size - strsh->sh_offset)
            continue;
        symtab = (const Elf64_Sym *)(map + sh[i].sh_offset);
        sym_count = sh[i].sh_size / sizeof(Elf64_Sym);
        strtab = (const char *)(map + strsh->sh_offset);
        for (size_t j = 0; j < sym_count; ++j) {
            if (symtab[j].st_name >= strsh->sh_size)
                continue;
            if (strcmp(strtab + symtab[j].st_name,
                       TEST_STATE_HIDDEN_SYMBOL) == 0 &&
                symtab[j].st_value != 0) {
                fn = (test_state_fn)((uintptr_t)info.dli_fbase +
                                     (uintptr_t)symtab[j].st_value);
                break;
            }
        }
        break;
    }
    munmap((void *)map, (size_t)st.st_size);
    return fn;
}

static int load_engine_api(void)
{
    const char *envp = getenv("WEFT_ENGINE_PATH");
    const char *cands[5];
    int n = 0;
    void *lib = NULL;
    if (envp != NULL && envp[0] != '\0')
        cands[n++] = envp;
    cands[n++] = "./libweft-engine.so";
    cands[n++] = "build/libweft-engine.so";
    cands[n++] = "libweft-engine.so";
    cands[n] = NULL;
    for (int i = 0; cands[i] != NULL; ++i) {
        lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (lib != NULL)
            break;
    }
    if (lib == NULL)
        return 0;
    memset(&g_api, 0, sizeof(g_api));
    g_api.lib = lib;
    g_api.init = (int (*)(const weft_engine_config *, weft_engine **))
        dlsym(lib, "weft_engine_init");
    g_api.cleanup = (void (*)(weft_engine *))dlsym(lib, "weft_engine_cleanup");
    g_api.dlopen = (void *(*)(weft_engine *, const char *, int))
        dlsym(lib, "weft_engine_dlopen");
    g_api.dlsym = (void *(*)(weft_engine *, void *, const char *))
        dlsym(lib, "weft_engine_dlsym");
    g_api.dlclose = (int (*)(weft_engine *, void *))
        dlsym(lib, "weft_engine_dlclose");
    g_api.dlerror = (const char *(*)(weft_engine *))
        dlsym(lib, "weft_engine_dlerror");
    g_api.call = (int (*)(weft_engine *, void *, weft_guest_regs *))
        dlsym(lib, "weft_engine_call");
    g_api.make_bridge = (void *(*)(weft_engine *, const void *, const char *,
                                   uint32_t))
        dlsym(lib, "weft_engine_make_callback_bridge");
    g_api.test_state = g_api.init ? lookup_hidden_state_hook(g_api.init)
                                  : NULL;
    if (!g_api.init || !g_api.cleanup || !g_api.dlopen || !g_api.dlsym ||
        !g_api.dlclose || !g_api.dlerror || !g_api.call || !g_api.make_bridge ||
        !g_api.test_state) {
        dlclose(lib);
        return 0;
    }
    return 1;
}

static int init_engine(weft_engine **out, int dynarec)
{
    weft_engine_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.dynarec = dynarec;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    return g_api.init(&cfg, out);
}

static int load_guest_symbols(weft_engine *e, void **h_out, void **bases,
                              void **outer_bases, void **tls_outer,
                              void **tls_inner, void **set_fs_alt,
                              void **set_fs, void **signal_outer,
                              void **signal_inner)
{
    void *h = g_api.dlopen(e, g_guest_so, RTLD_NOW | RTLD_GLOBAL);
    CHECK(h != NULL);
    if (!h) {
        fprintf(stderr, "engine dlerror: %s\n", g_api.dlerror(e));
        return -1;
    }
    *h_out = h;
    *bases = g_api.dlsym(e, h, "guest_reenter_corrupt_bases");
    *outer_bases = g_api.dlsym(e, h, "guest_reenter_outer_bases");
    *tls_outer = g_api.dlsym(e, h, "guest_tls_outer");
    *tls_inner = g_api.dlsym(e, h, "guest_tls_inner");
    *set_fs_alt = g_api.dlsym(e, h, "guest_set_fs_alt");
    *set_fs = g_api.dlsym(e, h, "guest_set_fs");
    *signal_outer = g_api.dlsym(e, h, "guest_signal_outer");
    *signal_inner = g_api.dlsym(e, h, "guest_signal_inner");
    CHECK(*bases && *outer_bases && *tls_outer && *tls_inner &&
          *set_fs_alt && *set_fs && *signal_outer && *signal_inner);
    return (*bases && *outer_bases && *tls_outer && *tls_inner &&
            *set_fs_alt && *set_fs && *signal_outer && *signal_inner)
               ? 0
               : -1;
}

static int run_mode(int dynarec)
{
    weft_engine *e = NULL;
    void *h = NULL;
    void *bases = NULL, *outer_bases = NULL, *tls_outer = NULL;
    void *tls_inner = NULL, *set_fs_alt = NULL, *set_fs = NULL;
    void *signal_outer = NULL, *signal_inner = NULL;
    void *br_bases, *br_tls, *br_sig_outer, *br_sig_inner;
    int rc = 0;
    int out = -1;

    CHECK_RC(init_engine(&e, dynarec), WEFT_OK);
    if (e == NULL)
        return -1;
    g_e = e;
    if (load_guest_symbols(e, &h, &bases, &outer_bases, &tls_outer,
                           &tls_inner, &set_fs_alt, &set_fs, &signal_outer,
                           &signal_inner) != 0) {
        g_api.cleanup(e);
        g_e = NULL;
        return -1;
    }
    br_bases = g_api.make_bridge(e, (const void *)&cb_reenter_bases, "iFi",
                                 401);
    br_tls = g_api.make_bridge(e, (const void *)&cb_reenter_tls, "iFi", 402);
    br_sig_outer =
        g_api.make_bridge(e, (const void *)&cb_signal_outer, "iFi", 403);
    br_sig_inner =
        g_api.make_bridge(e, (const void *)&cb_signal_inner, "iFi", 404);
    CHECK(br_bases && br_tls && br_sig_outer && br_sig_inner);

    g_inner_bases = bases;
    g_inner_tls = tls_inner;
    g_inner_signal = signal_inner;

    /* 1. Nested FS/GS base save/restore (same scenario as 4.9 red probe). */
    CHECK_RC(call_guest_ptr(outer_bases, (void *)&cb_reenter_bases, &out),
             WEFT_OK);
    CHECK(out == 0);

    /* 2. Top-level segment changes persist across calls (extended restore is
     *    nested-only); restore the original FS base afterwards. */
    {
        long long old_fs = tq(TF_FS_BASE, 0);
        CHECK(old_fs != 0);
        CHECK_RC(call_guest_void(set_fs_alt, &out), WEFT_OK);
        CHECK(out == 0);
        CHECK((long long)tq(TF_FS_BASE, 0) != old_fs);
        CHECK_RC(call_guest_u64(set_fs, (uint64_t)old_fs, &out), WEFT_OK);
        CHECK(out == 0);
        CHECK((long long)tq(TF_FS_BASE, 0) == old_fs);
    }

    /* 3. Nested TLS resize: outer FS base migrates to the new TLS block and
     *    outer __thread data survives; inner helper TLS works. */
    g_tls_before = (uintptr_t)tq(TF_TLSDATA_DATA, 0);
    CHECK(g_tls_before != 0);
    CHECK_RC(call_guest_ptr(tls_outer, (void *)&cb_reenter_tls, &out),
             WEFT_OK);
    CHECK(out == 0);

    /* 4. Critical section + deferred signal snapshot isolation. */
    g_api.test_state(e, TS_SET_CRITICAL, 2, 0);
    g_api.test_state(e, TS_SET_PROCESSING, 1, 0);
    CHECK(g_api.test_state(e, TS_DEFER, TEST_SIG, TEST_OUTER_CODE) == 1);
    CHECK(tq(TF_COUNT, 0) == 1 && tq(TF_PENDING, TEST_SIG) == 1);
    CHECK_RC(call_guest_ptr(signal_outer, (void *)&cb_signal_outer, &out),
             WEFT_OK);
    CHECK(out == 0);
    /* Outer state still intact after top-level return (not clobbered by
     * inner drop/restore). */
    CHECK(tq(TF_CRITICAL, 0) == 2 && tq(TF_PROCESSING, 0) == 1 &&
          tq(TF_COUNT, 0) == 1 && tq(TF_PENDING, TEST_SIG) == 1 &&
          tq(TF_SI_CODE, TEST_SIG) == TEST_OUTER_CODE);
    g_api.test_state(e, TS_CLEAR_SIGNALS, 0, 0);
    CHECK(tq(TF_CRITICAL, 0) == 0 && tq(TF_PROCESSING, 0) == 0 &&
          tq(TF_COUNT, 0) == 0 && tq(TF_PENDING, TEST_SIG) == 0);

    g_inner_bases = NULL;
    g_inner_tls = NULL;
    g_inner_signal = NULL;
    g_api.dlclose(e, h);
    g_api.cleanup(e);
    g_e = NULL;

    /* 5. Re-init must create a fresh context/generation; calls still work and
     *    do not reuse a stale emulator. */
    h = NULL;
    bases = outer_bases = tls_outer = tls_inner = NULL;
    set_fs_alt = set_fs = signal_outer = signal_inner = NULL;
    CHECK_RC(init_engine(&e, dynarec), WEFT_OK);
    if (e == NULL)
        return -1;
    g_e = e;
    if (load_guest_symbols(e, &h, &bases, &outer_bases, &tls_outer,
                           &tls_inner, &set_fs_alt, &set_fs, &signal_outer,
                           &signal_inner) != 0) {
        g_api.cleanup(e);
        g_e = NULL;
        return -1;
    }
    g_inner_bases = bases;
    g_inner_tls = tls_inner;
    g_inner_signal = signal_inner;
    CHECK(g_api.make_bridge(e, (const void *)&cb_reenter_bases, "iFi", 401) !=
          NULL);
    out = -1;
    CHECK_RC(call_guest_ptr(outer_bases, (void *)&cb_reenter_bases, &out),
             WEFT_OK);
    CHECK(out == 0);
    g_inner_bases = NULL;
    g_inner_tls = NULL;
    g_inner_signal = NULL;
    g_api.dlclose(e, h);
    g_api.cleanup(e);
    g_e = NULL;
    rc = 0;
    return rc;
}

int main(void)
{
#if defined(__SANITIZE_THREAD__) && __SANITIZE_THREAD__
    /* The real box64/libweft-engine.so is intentionally not TSan-instrumented
     * (separate project/build); its signal/JIT context setup conflicts with
     * the TSan runtime in the same process (DEADLYSIGNAL at null PC). Keep
     * this real-engine probe for ASan+UBSan and plain builds; pure-Weft TSan
     * lifecycle/reentrant stress covers instrumented state instead. */
    printf("[SKIP] stress.abi.reentrant: TSan runtime cannot coexist with "
           "unsanitized box64 engine/JIT signal path; covered by ASan+UBSan "
           "and plain runs\n");
    return WEFT_TEST_SKIP_RETURN_CODE;
#endif
    if (getenv("WEFT_FORCE_NO_ENGINE") != NULL &&
        strcmp(getenv("WEFT_FORCE_NO_ENGINE"), "0") != 0) {
        printf("[SKIP] stress.abi.reentrant: WEFT_FORCE_NO_ENGINE set\n");
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    if (!load_engine_api()) {
        printf("[SKIP] stress.abi.reentrant: libweft-engine.so/test hook "
               "not available\n");
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    if (system("command -v zig >/dev/null 2>&1") != 0) {
        printf("[SKIP] stress.abi.reentrant: zig not available\n");
        dlclose(g_api.lib);
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    if (build_guests() != 0) {
        dlclose(g_api.lib);
        return 1;
    }
    run_mode(0);
    run_mode(1);
    cleanup_tmp();
    dlclose(g_api.lib);
    if (g_fail != 0) {
        fprintf(stderr, "stress.abi.reentrant: %d/%d checks failed\n", g_fail,
                g_pass + g_fail);
        return 1;
    }
    printf("stress.abi.reentrant: %d checks passed\n", g_pass);
    return 0;
}
