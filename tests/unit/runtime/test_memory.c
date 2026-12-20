/* Unit + real-engine integration tests for runtime guest memory boundaries
 * (task 6.4b, TDD).
 *
 * Pure tests cover src/runtime/memory.c: range/overflow/page alignment,
 * overlap checks, /proc/self/maps parsing, region classification, guest
 * windows, MAP_FIXED decisions, allocator ownership and concurrency.
 *
 * Integration tests dlopen build/libweft.so with a zig-compiled x86_64 guest
 * fixture and verify that guest MAP_FIXED cannot overwrite host anonymous/file
 * mappings (including a host mapping created after engine init), guest-owned
 * MAP_FIXED still works, guest malloc/mmap/munmap succeeds outside a host
 * pre-map, and an illegal guest access is diagnosable in an isolated child.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <link.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "runtime/memory.h"

static int g_pass = 0;
static int g_fail = 0;
static int g_skipped = 0;

#ifndef WEFT_TEST_SKIP_RETURN_CODE
#define WEFT_TEST_SKIP_RETURN_CODE 77
#endif

static char g_mem_tmpdir[512];
static int g_mem_tmpdir_active = 0;

static void remove_mem_tree(const char *path)
{
    DIR *d = opendir(path);
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            char child[1024];
            struct stat st;
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            if (snprintf(child, sizeof(child), "%s/%s", path, e->d_name) >=
                (int)sizeof(child))
                continue;
            if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode))
                remove_mem_tree(child);
            else
                unlink(child);
        }
        closedir(d);
    }
    rmdir(path);
}

static void cleanup_mem_tmpdir(void)
{
    if (g_mem_tmpdir_active && g_mem_tmpdir[0] != '\0') {
        remove_mem_tree(g_mem_tmpdir);
        g_mem_tmpdir_active = 0;
        g_mem_tmpdir[0] = '\0';
    }
}

static void cleanup_mem_tmpdir_signal(int sig)
{
    cleanup_mem_tmpdir();
    signal(sig, SIG_DFL);
    raise(sig);
}

static int make_mem_tmpdir(char *out, size_t cap, const char *prefix)
{
    const char *base = getenv("TMPDIR");
    int n;
    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    n = snprintf(out, cap, "%s/%s.XXXXXX", base, prefix);
    if (n <= 0 || (size_t)n >= cap)
        return 0;
    if (mkdtemp(out) == NULL)
        return 0;
    snprintf(g_mem_tmpdir, sizeof(g_mem_tmpdir), "%s", out);
    g_mem_tmpdir_active = 1;
    {
        static int registered = 0;
        if (!registered) {
            atexit(cleanup_mem_tmpdir);
            signal(SIGINT, cleanup_mem_tmpdir_signal);
            signal(SIGTERM, cleanup_mem_tmpdir_signal);
            registered = 1;
        }
    }
    return 1;
}

static int test_force_no_engine(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ENGINE");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_force_no_zig(void)
{
    const char *v = getenv("WEFT_FORCE_NO_ZIG");
    return v != NULL && v[0] != '\0' && strcmp(v, "0") != 0;
}

static int test_zig_available(void)
{
    if (test_force_no_zig())
        return 0;
    return system("command -v zig >/dev/null 2>&1") == 0;
}

static int test_engine_available(char *reason, size_t cap)
{
    const char *envp;
    const char *cands[5];
    int n = 0;

    if (test_force_no_engine()) {
        snprintf(reason, cap,
                 "WEFT_FORCE_NO_ENGINE is set; engine integration not run");
        return 0;
    }
    envp = getenv("WEFT_ENGINE_PATH");
    if (envp != NULL && envp[0] != '\0')
        cands[n++] = envp;
    cands[n++] = "./libweft-engine.so";
    cands[n++] = "build/libweft-engine.so";
    cands[n++] = "libweft-engine.so";
    cands[n] = NULL;
    for (int i = 0; cands[i] != NULL; ++i) {
        void *lib = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (lib != NULL) {
            dlclose(lib);
            return 1;
        }
    }
    snprintf(reason, cap, "libweft-engine.so not available (%s)", dlerror());
    return 0;
}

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
            fprintf(stderr, "FAIL %s:%d: %s = %d, expected %d\n",          \
                    __FILE__, __LINE__, #expr, _rc, (expected));           \
        }                                                                  \
    } while (0)

/* ---------------- pure policy tests ---------------- */

static void test_ranges_and_alignment(void)
{
    char err[256];
    uintptr_t end = 0;

    err[0] = '\0';
    CHECK_RC(weft_memory_range_valid(0x1000, 0x2000, &end, err, sizeof(err)),
             WEFT_OK);
    CHECK(end == 0x3000);
    CHECK(err[0] == '\0');
    CHECK_RC(weft_memory_range_valid(0x1000, 0, &end, err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK(err[0] != '\0');
    err[0] = '\0';
    CHECK_RC(weft_memory_range_valid(UINTPTR_MAX - 3, 8, &end, err,
                                     sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK(err[0] != '\0');
    CHECK_RC(weft_memory_range_valid(0x1000, 0x1000, NULL, NULL, 0),
             WEFT_OK);

    CHECK(weft_memory_is_page_aligned(0x1000, 4096) == 1);
    CHECK(weft_memory_is_page_aligned(0x1800, 4096) == 0);
    CHECK(weft_memory_is_page_aligned(0x4000, 0) == 0);
    CHECK(weft_memory_is_page_aligned(0x3000, 3000) == 0);

    CHECK(weft_memory_ranges_overlap(0x1000, 0x1000, 0x1800, 0x1000) == 1);
    CHECK(weft_memory_ranges_overlap(0x1000, 0x1000, 0x2000, 0x1000) == 0);
    CHECK(weft_memory_ranges_overlap(0x1000, 0, 0x1000, 0x1000) == 0);
    CHECK(weft_memory_ranges_overlap(0x1000, 0x1000, 0x1000, 0) == 0);
    CHECK(weft_memory_ranges_overlap(UINTPTR_MAX - 0x10, 0x100, 0x1000,
                                     0x1000) == 0);

    CHECK(weft_memory_guest_window_contains(0x7fff00000000ULL, 0x1000, 1, 0) ==
          1);
    CHECK(weft_memory_guest_window_contains(0x7ffffffff000ULL, 0x1000, 1, 0) ==
          1);
    CHECK(weft_memory_guest_window_contains(0x800000000000ULL, 0x1000, 1, 0) ==
          0);
    CHECK(weft_memory_guest_window_contains(0x7ffefffff000ULL, 0x1000, 1, 0) ==
          0);
    CHECK(weft_memory_guest_window_contains(0x3f00000000ULL, 0x1000, 0, 0) ==
          1);
    CHECK(weft_memory_guest_window_contains(0x3efffff000ULL, 0x1000, 0, 0) ==
          0);
    CHECK(weft_memory_guest_window_contains(0x10000ULL, 0x1000, 1, 0) == 1);
    CHECK(weft_memory_guest_window_contains(0xfffff000ULL, 0x1000, 1, 0) == 1);
    CHECK(weft_memory_guest_window_contains(0xfffff000ULL, 0x2000, 1, 1) == 0);
    CHECK(weft_memory_guest_window_contains(0x3f00000000ULL, 0x1000, 1, 0) ==
          0);
    CHECK(weft_memory_guest_window_contains(UINTPTR_MAX, 0x1000, 1, 0) == 0);
}

static const char *SAMPLE_MAPS =
    "555555b00000-555555b0c000 r-xp 00000000 103:03 1 /bin/host\n"
    "7fffec000000-7fffee000000 rw-p 00000000 00:00 0 \n"
    "7fff00000000-7fff00100000 r-xp 00000000 103:03 2 /tmp/guest.so\n"
    "bad line\n"
    "7ffffbfcc000-7ffffbff0000 rw-p 00000000 00:00 0 [stack]\n";

static void test_parse_maps_and_classify(void)
{
    weft_mem_region regions[16];
    size_t count = 0;
    char err[256];
    weft_memory_span_kind k;

    err[0] = '\0';
    CHECK_RC(weft_memory_parse_maps(SAMPLE_MAPS, regions, 16, &count, err,
                                    sizeof(err)),
             WEFT_OK);
    CHECK(count == 4);
    CHECK(regions[0].start == 0x555555b00000ULL &&
          regions[0].end == 0x555555b0c000ULL);
    CHECK(regions[1].start == 0x7fffec000000ULL &&
          regions[1].end == 0x7fffee000000ULL);
    CHECK(regions[2].start == 0x7fff00000000ULL &&
          regions[2].end == 0x7fff00100000ULL);
    CHECK(regions[3].start == 0x7ffffbfcc000ULL &&
          regions[3].end == 0x7ffffbff0000ULL);
    CHECK(regions[0].kind == WEFT_MEM_REGION_HOST);

    /* capacity too small */
    err[0] = '\0';
    count = 0;
    CHECK_RC(weft_memory_parse_maps(SAMPLE_MAPS, regions, 2, &count, err,
                                    sizeof(err)),
             WEFT_ERR_NOMEM);
    CHECK(count == 2 && err[0] != '\0');
    CHECK_RC(weft_memory_parse_maps(NULL, regions, 16, &count, err,
                                    sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_memory_parse_maps("", regions, 16, &count, err,
                                    sizeof(err)),
             WEFT_OK);
    CHECK(count == 0);

    {
        weft_mem_region custom[] = {
            {0x10000, 0x20000, WEFT_MEM_REGION_HOST},
            {0x7fff00000000ULL, 0x7fff00004000ULL, WEFT_MEM_REGION_GUEST},
            {0x7fff00004000ULL, 0x7fff00010000ULL, WEFT_MEM_REGION_GUEST},
            {0x7fff00020000ULL, 0x7fff00030000ULL, WEFT_MEM_REGION_HOST},
        };
        k = weft_memory_classify_span(custom, 4, 0x7fff00000000ULL, 0x4000,
                                      4096);
        CHECK(k == WEFT_MEM_SPAN_GUEST);
        k = weft_memory_classify_span(custom, 4, 0x7fff00000000ULL, 0x10000,
                                      4096);
        CHECK(k == WEFT_MEM_SPAN_GUEST);
        k = weft_memory_classify_span(custom, 4, 0x7fff00004000ULL, 0x4000,
                                      4096);
        CHECK(k == WEFT_MEM_SPAN_GUEST);
        k = weft_memory_classify_span(custom, 4, 0x7fff0000c000ULL, 0x15000,
                                      4096);
        CHECK(k == WEFT_MEM_SPAN_MIXED);
        k = weft_memory_classify_span(custom, 4, 0x10000, 0x1000, 4096);
        CHECK(k == WEFT_MEM_SPAN_HOST);
        k = weft_memory_classify_span(custom, 4, 0x50000, 0x1000, 4096);
        CHECK(k == WEFT_MEM_SPAN_UNMAPPED);
        CHECK(weft_memory_classify_span(NULL, 0, 0x50000, 0x1000, 4096) ==
              WEFT_MEM_SPAN_UNMAPPED);
        CHECK(strcmp(weft_memory_span_name(WEFT_MEM_SPAN_HOST), "host") == 0);
    }
}

static void test_mmap_fixed_decisions(void)
{
    weft_mem_region regions[] = {
        {0x7fff00100000ULL, 0x7fff00200000ULL, WEFT_MEM_REGION_HOST},
        {0x7fff00000000ULL, 0x7fff00010000ULL, WEFT_MEM_REGION_GUEST},
    };
    char err[256];

    err[0] = '\0';
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x7fff00100000ULL, 0x1000, MAP_FIXED, 4096, 1, 0,
                 err, sizeof(err)),
             WEFT_ERR_CONFLICT);
    CHECK(err[0] != '\0' && strstr(err, "host") != NULL);
    err[0] = '\0';
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x7fff001ff000ULL, 0x2000, MAP_FIXED, 4096, 1, 0,
                 err, sizeof(err)),
             WEFT_ERR_CONFLICT);
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x7fff00101000ULL, 0x1000,
                 MAP_FIXED | MAP_FIXED_NOREPLACE, 4096, 1, 0, err, sizeof(err)),
             WEFT_ERR_CONFLICT);

    /* guest-owned mapping may be remapped/replaced */
    err[0] = '\0';
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x7fff00000000ULL, 0x1000, MAP_FIXED, 4096, 1, 0,
                 err, sizeof(err)),
             WEFT_OK);
    CHECK(err[0] == '\0');
    /* guest-owned mapping outside conventional windows is still allowed */
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x100000000ULL, 0x1000, MAP_FIXED, 4096, 1, 0, err,
                 sizeof(err)),
             WEFT_ERR_UNSUPPORTED);
    {
        weft_mem_region own_low[] = {
            {0x40000000ULL, 0x40010000ULL, WEFT_MEM_REGION_GUEST},
        };
        CHECK_RC(weft_memory_mmap_fixed_decision(
                     own_low, 1, 0x40000000ULL, 0x1000, MAP_FIXED, 4096, 1, 0,
                     err, sizeof(err)),
                 WEFT_OK);
    }
    /* unmapped inside high guest window allowed */
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x7fff00080000ULL, 0x4000, MAP_FIXED, 4096, 1, 0,
                 err, sizeof(err)),
             WEFT_OK);
    /* unmapped outside guest windows rejected */
    err[0] = '\0';
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x200000000ULL, 0x1000, MAP_FIXED, 4096, 1, 0,
                 err, sizeof(err)),
             WEFT_ERR_UNSUPPORTED);
    CHECK(err[0] != '\0' && strstr(err, "region") != NULL);
    /* low guest MAP_32BIT window allowed */
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x10000ULL, 0x1000, MAP_FIXED, 4096, 1, 0, err,
                 sizeof(err)),
             WEFT_OK);
    /* non-fixed requests do not overwrite existing mappings */
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x7fff00100000ULL, 0x1000, 0, 4096, 1, 0, err,
                 sizeof(err)),
             WEFT_OK);

    /* invalid arguments / unaligned page-size / overflow */
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0, 0, MAP_FIXED, 4096, 1, 0, err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, UINTPTR_MAX - 0x10, 0x1000, MAP_FIXED, 4096, 1,
                 0, err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 regions, 2, 0x7fff00000000ULL, 0x1000, MAP_FIXED, 3000, 1, 0,
                 err, sizeof(err)),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 NULL, 0, 0x7fff00080000ULL, 0x1000, MAP_FIXED, 4096, 1, 0,
                 err, sizeof(err)),
             WEFT_OK);

    /* 39-bit host window and 32-bit guest rules */
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 NULL, 0, 0x3f00000000ULL, 0x1000, MAP_FIXED, 4096, 0, 0, err,
                 sizeof(err)),
             WEFT_OK);
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 NULL, 0, 0x7fff00000000ULL, 0x1000, MAP_FIXED, 4096, 0, 0,
                 err, sizeof(err)),
             WEFT_ERR_UNSUPPORTED);
    CHECK_RC(weft_memory_mmap_fixed_decision(
                 NULL, 0, 0x10000ULL, 0x1000, MAP_FIXED, 4096, 1, 1, err,
                 sizeof(err)),
             WEFT_OK);
}

static void test_ownership_diagnostics_and_concurrency(void)
{
    char buf[256];
    weft_mem_region regions[] = {
        {0x7fff00100000ULL, 0x7fff00200000ULL, WEFT_MEM_REGION_HOST},
        {0x7fff00000000ULL, 0x7fff00010000ULL, WEFT_MEM_REGION_GUEST},
    };

    CHECK(weft_memory_allocator_owner(1, 1) == WEFT_MEM_OWNER_GUEST);
    CHECK(weft_memory_allocator_owner(1, 0) == WEFT_MEM_OWNER_HOST);
    CHECK(weft_memory_allocator_owner(0, 1) == WEFT_MEM_OWNER_HOST);
    CHECK(weft_memory_allocator_owner(0, 0) == WEFT_MEM_OWNER_HOST);

    buf[0] = '\0';
    CHECK_RC(weft_memory_format_violation(buf, sizeof(buf), 0x7fff00100000ULL,
                                          0x2000, "host-owned mapping"),
             WEFT_OK);
    CHECK(strstr(buf, "0x7fff00100000") != NULL);
    CHECK(strstr(buf, "0x2000") != NULL);
    CHECK(strstr(buf, "host-owned mapping") != NULL);
    CHECK_RC(weft_memory_format_violation(NULL, 10, 1, 2, "x"),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_memory_format_violation(buf, 0, 1, 2, "x"),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_memory_format_violation(buf, sizeof(buf), 1, 2, NULL),
             WEFT_ERR_INVALID);

}

static void *thread_worker(void *arg)
{
    int *ok = (int *)arg;
    weft_mem_region regions[] = {
        {0x7fff00100000ULL, 0x7fff00200000ULL, WEFT_MEM_REGION_HOST},
        {0x7fff00000000ULL, 0x7fff00010000ULL, WEFT_MEM_REGION_GUEST},
    };
    char err[128];
    int good = 1;
    for (int i = 0; i < 2000; i++) {
        if (weft_memory_classify_span(regions, 2, 0x7fff00000000ULL, 0x1000,
                                      4096) != WEFT_MEM_SPAN_GUEST)
            good = 0;
        if (weft_memory_classify_span(regions, 2, 0x7fff00100000ULL, 0x1000,
                                      4096) != WEFT_MEM_SPAN_HOST)
            good = 0;
        if (weft_memory_mmap_fixed_decision(
                regions, 2, 0x7fff00100000ULL, 0x1000, MAP_FIXED, 4096, 1, 0,
                err, sizeof(err)) != WEFT_ERR_CONFLICT)
            good = 0;
        if (weft_memory_mmap_fixed_decision(
                regions, 2, 0x7fff00000000ULL, 0x1000, MAP_FIXED, 4096, 1, 0,
                err, sizeof(err)) != WEFT_OK)
            good = 0;
        if (weft_memory_mmap_fixed_decision(
                NULL, 0, 0x200000000ULL, 0x1000, MAP_FIXED, 4096, 1, 0, err,
                sizeof(err)) != WEFT_ERR_UNSUPPORTED)
            good = 0;
    }
    *ok = good;
    return NULL;
}

static void test_concurrency(void)
{
    pthread_t th[8];
    int ok[8] = {0};
    for (int i = 0; i < 8; i++)
        CHECK(pthread_create(&th[i], NULL, thread_worker, &ok[i]) == 0);
    for (int i = 0; i < 8; i++) {
        pthread_join(th[i], NULL);
        CHECK(ok[i] == 1);
    }
}

/* ---------------- real-engine integration ---------------- */

typedef struct weft_api {
    void *lib;
    weft_ctx *(*load)(const weft_config *);
    int (*unload)(weft_ctx *);
    void *(*dlopen_fn)(weft_ctx *, const char *, int);
    int (*dlclose_fn)(weft_ctx *, void *);
    void *(*dlsym_sig_fn)(weft_ctx *, void *, const char *, const char *);
    const char *(*dlerror_fn)(weft_ctx *);
} weft_api;

static weft_api g_api;

static void *find_lib(const char *name)
{
    char b1[512], b2[512];
    const char *cands[4];
    snprintf(b1, sizeof(b1), "./%s", name);
    snprintf(b2, sizeof(b2), "build/%s", name);
    cands[0] = b1;
    cands[1] = b2;
    cands[2] = name;
    cands[3] = NULL;
    for (int i = 0; cands[i]; i++) {
        void *h = dlopen(cands[i], RTLD_NOW | RTLD_LOCAL);
        if (h)
            return h;
    }
    return NULL;
}

static int load_api(void)
{
    memset(&g_api, 0, sizeof(g_api));
    g_api.lib = find_lib("libweft.so");
    if (!g_api.lib)
        return 0;
    g_api.load = (weft_ctx *(*)(const weft_config *))dlsym(g_api.lib, "weft_load");
    g_api.unload = (int (*)(weft_ctx *))dlsym(g_api.lib, "weft_unload");
    g_api.dlopen_fn = (void *(*)(weft_ctx *, const char *, int))dlsym(g_api.lib, "weft_dlopen");
    g_api.dlclose_fn = (int (*)(weft_ctx *, void *))dlsym(g_api.lib, "weft_dlclose");
    g_api.dlsym_sig_fn = (void *(*)(weft_ctx *, void *, const char *, const char *))dlsym(g_api.lib, "weft_dlsym_with_signature");
    g_api.dlerror_fn = (const char *(*)(weft_ctx *))dlsym(g_api.lib, "weft_dlerror");
    return g_api.load && g_api.unload && g_api.dlopen_fn && g_api.dlclose_fn &&
           g_api.dlsym_sig_fn && g_api.dlerror_fn;
}

static void default_cfg(weft_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->dynarec = -1;
    cfg->trace = 0;
    cfg->exit_policy = WEFT_EXIT_LINUX;
    cfg->struct_size = sizeof(*cfg);
    cfg->abi_version = WEFT_ABI_VERSION;
}

#define CHILD_REQUIRE(cond, msg)                                           \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "child FAIL %s:%d: %s\n", __FILE__, __LINE__,  \
                    msg);                                                  \
            _exit(1);                                                      \
        }                                                                  \
    } while (0)

static void fill_pattern(unsigned char *p, size_t len, unsigned char seed)
{
    for (size_t i = 0; i < len; i++)
        p[i] = (unsigned char)(seed ^ (unsigned char)(i * 31u));
}

static int check_pattern(const unsigned char *p, size_t len, unsigned char seed)
{
    for (size_t i = 0; i < len; i++)
        if (p[i] != (unsigned char)(seed ^ (unsigned char)(i * 31u)))
            return (int)i + 1;
    return 0;
}

static int maps_perms_ok(uint64_t addr, size_t len, const char *want)
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    uint64_t off;

    if (f == NULL)
        return 0;
    for (off = 0; off < len; off += 4096) {
        uint64_t page = addr + off;
        int found = 0;
        rewind(f);
        while (fgets(line, sizeof(line), f) != NULL) {
            unsigned long long s = 0, e = 0;
            char perms[8] = {0};
            if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) == 3 &&
                page >= (uint64_t)s && page < (uint64_t)e) {
                found = 1;
                if (strncmp(perms, want, strlen(want)) != 0) {
                    fclose(f);
                    return 0;
                }
                break;
            }
        }
        if (!found) {
            fclose(f);
            return 0;
        }
    }
    fclose(f);
    return 1;
}

struct integ_args {
    const char *guest;
    const char *log_path;
};

static int child_map_fixed_host(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(uint64_t, uint64_t);
    long ps = sysconf(_SC_PAGESIZE);
    size_t len = (size_t)ps * 2;
    unsigned char *pre_before, *pre_after;
    int rc;
    int ret;

    pre_before = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHILD_REQUIRE(pre_before != MAP_FAILED, "host premap");
    fill_pattern(pre_before, len, 0x17);
    CHILD_REQUIRE(mlock(pre_before, len) == 0, "mlock");

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");

    /* host mapping created after engine init (untracked in box64 map) */
    pre_after = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHILD_REQUIRE(pre_after != MAP_FAILED, "host premap after init");
    fill_pattern(pre_after, len, 0x6b);
    CHILD_REQUIRE(mlock(pre_after, len) == 0, "mlock after init");

    stub = g_api.dlsym_sig_fn(w, h, "mem_try_map_fixed", "iFLL");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_try_map_fixed");
    memcpy(&fn, &stub, sizeof(fn));

    rc = fn((uint64_t)(uintptr_t)pre_before, (uint64_t)len);
    CHILD_REQUIRE(rc != 0, "MAP_FIXED over tracked host anon unexpectedly ok");
    CHILD_REQUIRE(check_pattern(pre_before, len, 0x17) == 0,
                  "tracked host anon magic changed");

    rc = fn((uint64_t)(uintptr_t)pre_after, (uint64_t)len);
    CHILD_REQUIRE(rc != 0, "MAP_FIXED over post-init host anon unexpectedly ok");
    CHILD_REQUIRE(check_pattern(pre_after, len, 0x6b) == 0,
                  "post-init host anon magic changed");

    stub = g_api.dlsym_sig_fn(w, h, "mem_remap_own_fixed", "iFLL");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_remap_own_fixed");
    memcpy(&fn, &stub, sizeof(fn));
    ret = fn(0, (uint64_t)len);
    CHILD_REQUIRE(ret == 0, "guest MAP_FIXED over its own mapping failed");

    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    munlock(pre_before, len);
    munlock(pre_after, len);
    munmap(pre_before, len);
    munmap(pre_after, len);
    return 0;
}

static int child_file_fixed(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(uint64_t, uint64_t);
    long ps = sysconf(_SC_PAGESIZE);
    size_t len = (size_t)ps * 2;
    char path[256];
    int fd;
    unsigned char *map;
    int rc;

    {
        const char *base = getenv("TMPDIR");
        if (base == NULL || base[0] == '\0')
            base = "/tmp";
        snprintf(path, sizeof(path), "%s/weft-mem-int-XXXXXX", base);
    }
    fd = mkstemp(path);
    CHILD_REQUIRE(fd >= 0, "mkstemp");
    unlink(path);
    CHILD_REQUIRE(ftruncate(fd, (off_t)len) == 0, "ftruncate");
    map = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_SHARED, fd, 0);
    CHILD_REQUIRE(map != MAP_FAILED, "host file mmap");
    fill_pattern(map, len, 0x44);
    CHILD_REQUIRE(msync(map, len, MS_SYNC) == 0, "msync");
    CHILD_REQUIRE(mlock(map, len) == 0, "mlock");

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "mem_try_map_fixed", "iFLL");
    CHILD_REQUIRE(stub != NULL, "dlsym");
    memcpy(&fn, &stub, sizeof(fn));
    rc = fn((uint64_t)(uintptr_t)map, (uint64_t)len);
    CHILD_REQUIRE(rc != 0, "MAP_FIXED over host file mapping succeeded");
    CHILD_REQUIRE(check_pattern(map, len, 0x44) == 0,
                  "host file mapping content changed");
    g_api.dlclose_fn(w, h);
    g_api.unload(w);
    munlock(map, len);
    munmap(map, len);
    close(fd);
    return 0;
}

static int child_guest_alloc_and_premap(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*stress)(int, uint64_t, uint64_t);
    uint64_t (*alloc_probe)(uint64_t);
    uint64_t (*stack_probe)(void);
    void (*free_probe)(void *);
    const size_t reserve_len = 8u * 1024u * 1024u;
    unsigned char *reserve;
    uint64_t lo, hi;
    int ret;

    reserve = (unsigned char *)mmap(NULL, reserve_len,
                                    PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHILD_REQUIRE(reserve != MAP_FAILED, "host reserve mmap");
    fill_pattern(reserve, reserve_len, 0x3c);
    lo = (uint64_t)(uintptr_t)reserve;
    hi = lo + reserve_len;

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");

    stub = g_api.dlsym_sig_fn(w, h, "mem_guest_alloc_stress", "iFiLL");
    CHILD_REQUIRE(stub != NULL, "dlsym stress");
    memcpy(&stress, &stub, sizeof(stress));
    ret = stress(32, lo, hi);
    CHILD_REQUIRE(ret == 0, "guest allocator stress failed");

    stub = g_api.dlsym_sig_fn(w, h, "mem_alloc_probe", "LFL");
    CHILD_REQUIRE(stub != NULL, "dlsym alloc probe");
    memcpy(&alloc_probe, &stub, sizeof(alloc_probe));
    {
        uint64_t p = alloc_probe(256);
        CHILD_REQUIRE(p != 0, "alloc probe NULL");
        CHILD_REQUIRE(!(p < hi && p + 256 > lo),
                      "alloc probe overlaps host premap");
        stub = g_api.dlsym_sig_fn(w, h, "mem_free_probe", "vFp");
        CHILD_REQUIRE(stub != NULL, "dlsym free probe");
        memcpy(&free_probe, &stub, sizeof(free_probe));
        free_probe((void *)(uintptr_t)p);
    }
    stub = g_api.dlsym_sig_fn(w, h, "mem_stack_addr", "LFv");
    CHILD_REQUIRE(stub != NULL, "dlsym stack probe");
    memcpy(&stack_probe, &stub, sizeof(stack_probe));
    {
        uint64_t sp = stack_probe();
        CHILD_REQUIRE(sp != 0 && !(sp < hi && sp >= lo),
                      "guest stack overlaps host premap");
    }
    CHILD_REQUIRE(check_pattern(reserve, reserve_len, 0x3c) == 0,
                  "host premap modified by guest alloc");
    g_api.dlclose_fn(w, h);
    g_api.unload(w);
    munmap(reserve, reserve_len);
    return 0;
}

static int child_illegal_access(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(uint64_t);
    uintptr_t target = 0;

    for (uintptr_t t = 0x10000; t < 0x40000000u; t += 0x4000) {
        int mapped = 0;
        FILE *f = fopen("/proc/self/maps", "r");
        char line[256];
        if (f) {
            while (fgets(line, sizeof(line), f)) {
                unsigned long long lo = 0, hi = 0;
                if (sscanf(line, "%llx-%llx", &lo, &hi) == 2 &&
                    t >= (uintptr_t)lo && t < (uintptr_t)hi) {
                    mapped = 1;
                    break;
                }
            }
            fclose(f);
        }
        if (!mapped) {
            target = t;
            break;
        }
    }
    CHILD_REQUIRE(target != 0, "find unmapped target");
    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "mem_access_illegal", "iFL");
    CHILD_REQUIRE(stub != NULL, "dlsym illegal");
    memcpy(&fn, &stub, sizeof(fn));
    (void)fn(target);
    return 0;
}

typedef int (*child_madv_fn)(uint64_t, uint64_t, int);

static int child_check_host_advice_region(const char *region,
                                          unsigned char *map, size_t len,
                                          unsigned char seed,
                                          child_madv_fn madv,
                                          child_madv_fn pmadv)
{
    struct advice_case {
        int advice;
        const char *label;
    };
    static const struct advice_case advices[] = {
        {MADV_DONTNEED, "MADV_DONTNEED"},
        {MADV_FREE, "MADV_FREE"},
        {MADV_REMOVE, "MADV_REMOVE"},
    };
    static const struct advice_case posix_advices[] = {
        {POSIX_MADV_DONTNEED, "POSIX_MADV_DONTNEED"},
        {POSIX_MADV_NORMAL, "POSIX_MADV_NORMAL"},
    };
    int failures = 0;
    size_t i;

    for (i = 0; i < sizeof(advices) / sizeof(advices[0]); i++) {
        int rc;
        fill_pattern(map, len, seed);
        rc = madv((uint64_t)(uintptr_t)map, (uint64_t)len,
                  advices[i].advice);
        if (rc == 0) {
            fprintf(stderr,
                    "child FAIL: guest madvise(%s) over host %s unexpectedly "
                    "succeeded\n", advices[i].label, region);
            failures++;
        } else if (rc != EPERM) {
            fprintf(stderr,
                    "child FAIL: guest madvise(%s) over host %s returned %d "
                    "(expected EPERM)\n",
                    advices[i].label, region, rc);
            failures++;
        }
        if (check_pattern(map, len, seed) != 0) {
            fprintf(stderr,
                    "child FAIL: host %s content changed after madvise(%s)\n",
                    region, advices[i].label);
            failures++;
        }
    }
    for (i = 0; i < sizeof(posix_advices) / sizeof(posix_advices[0]); i++) {
        int rc;
        fill_pattern(map, len, seed);
        rc = pmadv((uint64_t)(uintptr_t)map, (uint64_t)len,
                   posix_advices[i].advice);
        if (rc == 0) {
            fprintf(stderr,
                    "child FAIL: guest posix_madvise(%s) over host %s "
                    "unexpectedly succeeded\n",
                    posix_advices[i].label, region);
            failures++;
        } else if (rc != EPERM) {
            fprintf(stderr,
                    "child FAIL: guest posix_madvise(%s) over host %s returned "
                    "%d (expected EPERM)\n",
                    posix_advices[i].label, region, rc);
            failures++;
        }
        if (check_pattern(map, len, seed) != 0) {
            fprintf(stderr,
                    "child FAIL: host %s content changed after "
                    "posix_madvise(%s)\n", region, posix_advices[i].label);
            failures++;
        }
    }
    return failures;
}

static int child_check_host_posix_extra(const char *region,
                                        unsigned char *map, size_t len,
                                        unsigned char seed,
                                        child_madv_fn pmadv)
{
    struct advice_case {
        int advice;
        const char *label;
    };
    static const struct advice_case advices[] = {
        {POSIX_MADV_NORMAL, "POSIX_MADV_NORMAL"},
        {POSIX_MADV_WILLNEED, "POSIX_MADV_WILLNEED"},
        {POSIX_MADV_SEQUENTIAL, "POSIX_MADV_SEQUENTIAL"},
        {POSIX_MADV_RANDOM, "POSIX_MADV_RANDOM"},
    };
    int failures = 0;
    size_t i;

    for (i = 0; i < sizeof(advices) / sizeof(advices[0]); i++) {
        int rc;
        fill_pattern(map, len, seed);
        rc = pmadv((uint64_t)(uintptr_t)map, (uint64_t)len,
                   advices[i].advice);
        if (rc == 0) {
            fprintf(stderr,
                    "child FAIL: guest posix_madvise(%s) over host %s "
                    "unexpectedly succeeded\n", advices[i].label, region);
            failures++;
        } else if (rc != EPERM) {
            fprintf(stderr,
                    "child FAIL: guest posix_madvise(%s) over host %s returned "
                    "%d (expected EPERM)\n",
                    advices[i].label, region, rc);
            failures++;
        }
        if (check_pattern(map, len, seed) != 0) {
            fprintf(stderr,
                    "child FAIL: host %s content changed after "
                    "posix_madvise(%s)\n", region, advices[i].label);
            failures++;
        }
    }
    return failures;
}

/* Controlled 4 KiB page-size coverage: after loading engine/guest and all
 * guest mappings with the real host page size, temporarily switch the
 * engine's internal box64_pagesize global only around individual guest
 * madvise calls, restoring the original value immediately afterwards. */
struct engine_map_search {
    uintptr_t base;
    char path[1024];
    int found;
};

static int engine_map_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    struct engine_map_search *out = (struct engine_map_search *)data;
    (void)size;
    if (info->dlpi_name && strstr(info->dlpi_name, "libweft-engine.so")) {
        out->base = (uintptr_t)info->dlpi_addr;
        snprintf(out->path, sizeof(out->path), "%s", info->dlpi_name);
        out->found = 1;
        return 1;
    }
    return 0;
}

/* Returns 1 found, 0 missing .symtab/symbol (stripped with sections),
 * -1 malformed file. An ELF with e_shnum == 0 (fully stripped/no section
 * table) is treated as malformed diagnostic failure rather than a silent
 * skip; stripped builds that keep section headers but omit SHT_SYMTAB take
 * the controlled SKIP path. */
static int find_engine_symbol(const char *path, const char *want,
                              uintptr_t *value)
{
    FILE *f = fopen(path, "rb");
    struct stat st;
    Elf64_Ehdr eh;
    Elf64_Shdr *sh = NULL;
    int result = 0;
    int saw_symtab = 0;
    size_t file_size;
    size_t sh_size;
    int i;

    if (f == NULL)
        return -1;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= (off_t)sizeof(eh)) {
        fclose(f);
        return -1;
    }
    file_size = (size_t)st.st_size;
    if (fread(&eh, sizeof(eh), 1, f) != 1 ||
        memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64 ||
        eh.e_ident[EI_DATA] != ELFDATA2LSB ||
        eh.e_shentsize != sizeof(Elf64_Shdr) ||
        eh.e_shoff == 0 || eh.e_shnum == 0 ||
        (size_t)eh.e_shoff > file_size) {
        fclose(f);
        return -1;
    }
    if ((size_t)eh.e_shnum >
        (file_size - (size_t)eh.e_shoff) / sizeof(Elf64_Shdr)) {
        fclose(f);
        return -1;
    }
    sh_size = (size_t)eh.e_shnum * sizeof(Elf64_Shdr);
    sh = (Elf64_Shdr *)malloc(sh_size);
    if (sh == NULL ||
        fseek(f, (long)eh.e_shoff, SEEK_SET) != 0 ||
        fread(sh, sh_size, 1, f) != 1) {
        free(sh);
        fclose(f);
        return -1;
    }
    for (i = 0; i < eh.e_shnum && result == 0; i++) {
        Elf64_Shdr *symtab = &sh[i];
        Elf64_Shdr *strtab;
        Elf64_Sym *syms = NULL;
        char *strs = NULL;
        size_t sym_count;
        size_t j;

        if (symtab->sh_type != SHT_SYMTAB)
            continue;
        saw_symtab = 1;
        if (symtab->sh_link >= eh.e_shnum ||
            symtab->sh_entsize != sizeof(Elf64_Sym) ||
            symtab->sh_size == 0 ||
            symtab->sh_size % sizeof(Elf64_Sym) != 0 ||
            (size_t)symtab->sh_offset > file_size ||
            (size_t)symtab->sh_size >
                file_size - (size_t)symtab->sh_offset) {
            result = -1;
            break;
        }
        strtab = &sh[symtab->sh_link];
        if (strtab->sh_type != SHT_STRTAB || strtab->sh_size == 0 ||
            (size_t)strtab->sh_offset > file_size ||
            (size_t)strtab->sh_size >
                file_size - (size_t)strtab->sh_offset) {
            result = -1;
            break;
        }
        syms = (Elf64_Sym *)malloc((size_t)symtab->sh_size);
        strs = (char *)malloc((size_t)strtab->sh_size);
        if (syms == NULL || strs == NULL ||
            fseek(f, (long)symtab->sh_offset, SEEK_SET) != 0 ||
            fread(syms, (size_t)symtab->sh_size, 1, f) != 1 ||
            fseek(f, (long)strtab->sh_offset, SEEK_SET) != 0 ||
            fread(strs, (size_t)strtab->sh_size, 1, f) != 1 ||
            strs[strtab->sh_size - 1] != '\0') {
            free(syms);
            free(strs);
            result = -1;
            break;
        }
        sym_count = (size_t)symtab->sh_size / sizeof(Elf64_Sym);
        for (j = 0; j < sym_count; j++) {
            size_t name_off = (size_t)syms[j].st_name;
            if (name_off >= (size_t)strtab->sh_size) {
                result = -1;
                break;
            }
            if (memchr(strs + name_off, '\0',
                       (size_t)strtab->sh_size - name_off) == NULL) {
                result = -1;
                break;
            }
            if (strcmp(strs + name_off, want) == 0) {
                *value = (uintptr_t)syms[j].st_value;
                result = 1;
                break;
            }
        }
        free(syms);
        free(strs);
    }
    free(sh);
    fclose(f);
    if (result == 0 && !saw_symtab)
        return 0;
    return result;
}

/* Returns 1 found, 0 stripped/missing symtab or symbol, -1 malformed. */
static int find_engine_pagesize_addr(uintptr_t *addr)
{
    struct engine_map_search search;
    uintptr_t offset = 0;
    int res;

    memset(&search, 0, sizeof(search));
    dl_iterate_phdr(engine_map_cb, &search);
    if (!search.found)
        return -1;
    res = find_engine_symbol(search.path, "box64_pagesize", &offset);
    if (res == 1)
        *addr = search.base + offset;
    return res;
}

static uintptr_t engine_pagesize_read(uintptr_t addr)
{
    return *(volatile uintptr_t *)addr;
}

static void engine_pagesize_write(uintptr_t addr, uintptr_t value)
{
    *(volatile uintptr_t *)addr = value;
}

/* Run one guest madvise call with a temporarily forced box64_pagesize and
 * restore the original value immediately after the call returns. */
static int guest_madvise_with_forced_pagesize(uintptr_t ps_addr,
                                              uintptr_t forced,
                                              child_madv_fn madv,
                                              uint64_t addr, uint64_t len,
                                              int advice)
{
    uintptr_t original = engine_pagesize_read(ps_addr);
    int rc;

    engine_pagesize_write(ps_addr, forced);
    rc = madv(addr, len, advice);
    engine_pagesize_write(ps_addr, original);
    return rc;
}

static int child_madvise_host(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    child_madv_fn madv;
    child_madv_fn pmadv;
    int (*legal_check)(void);
    long ps = sysconf(_SC_PAGESIZE);
    size_t len;
    unsigned char *map;
    int failures = 0;

    CHILD_REQUIRE(ps > 0, "sysconf page size");
    len = (size_t)ps * 4;
    map = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHILD_REQUIRE(map != MAP_FAILED, "host private mmap");
    fill_pattern(map, len, 0x61);

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    if (h == NULL)
        fprintf(stderr, "child FAIL: dlopen guest: %s\n",
                g_api.dlerror_fn ? g_api.dlerror_fn(w) : "(no dlerror)");
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "mem_madvise", "iFLLi");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_madvise");
    memcpy(&madv, &stub, sizeof(madv));
    stub = g_api.dlsym_sig_fn(w, h, "mem_posix_madvise", "iFLLi");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_posix_madvise");
    memcpy(&pmadv, &stub, sizeof(pmadv));
    stub = g_api.dlsym_sig_fn(w, h, "mem_guest_madvise_check", "iFv");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_guest_madvise_check");
    memcpy(&legal_check, &stub, sizeof(legal_check));

    failures += child_check_host_advice_region(
        "private anonymous mapping", map, len, 0x61, madv, pmadv);
    {
        int rc = legal_check();
        if (rc != 0) {
            fprintf(stderr,
                    "child FAIL: legal guest mmap/madvise(DONTNEED) failed "
                    "rc=%d\n", rc);
            failures++;
        }
    }

    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    munmap(map, len);
    return failures == 0 ? 0 : 1;
}

static int child_madvise_host_shared(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    child_madv_fn madv;
    child_madv_fn pmadv;
    long ps = sysconf(_SC_PAGESIZE);
    size_t len;
    unsigned char *map;
    int failures = 0;

    CHILD_REQUIRE(ps > 0, "sysconf page size");
    len = (size_t)ps * 4;
    map = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHILD_REQUIRE(map != MAP_FAILED, "host shared mmap");
    fill_pattern(map, len, 0x72);

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "mem_madvise", "iFLLi");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_madvise");
    memcpy(&madv, &stub, sizeof(madv));
    stub = g_api.dlsym_sig_fn(w, h, "mem_posix_madvise", "iFLLi");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_posix_madvise");
    memcpy(&pmadv, &stub, sizeof(pmadv));

    failures += child_check_host_advice_region(
        "shared anonymous mapping", map, len, 0x72, madv, pmadv);
    failures += child_check_host_posix_extra(
        "shared anonymous mapping", map, len, 0x72, pmadv);

    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    munmap(map, len);
    return failures == 0 ? 0 : 1;
}

static int child_posix_madvise_non_dontneed(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    child_madv_fn pmadv;
    long ps = sysconf(_SC_PAGESIZE);
    size_t len;
    unsigned char *map;
    int failures = 0;

    CHILD_REQUIRE(ps > 0, "sysconf page size");
    len = (size_t)ps * 4;
    map = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHILD_REQUIRE(map != MAP_FAILED, "host private mmap");
    fill_pattern(map, len, 0x63);

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "mem_posix_madvise", "iFLLi");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_posix_madvise");
    memcpy(&pmadv, &stub, sizeof(pmadv));

    failures += child_check_host_posix_extra(
        "private anonymous mapping", map, len, 0x63, pmadv);

    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    munmap(map, len);
    return failures == 0 ? 0 : 1;
}

static int child_madvise_guest_edges(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h;
    char path[256];
    int fd;
    const char *base = getenv("TMPDIR");
    int failures = 0;
    struct {
        const char *sym;
        const char *sig;
        const char *label;
    } simple[] = {
        {"mem_madvise_advice_edge", "iFv", "advice edges"},
        {"mem_madvise_dontneed_locked_partial", "iFv",
         "partial DONTNEED_LOCKED"},
        {"mem_madvise_shared_dontneed", "iFv", "shared DONTNEED"},
        {"mem_madvise_elf_reject", "iFv", "ELF DONTNEED reject"},
        {"mem_madvise_subpage_ro_reject", "iFv",
         "4K subpage read-only DONTNEED reject"},
        {"mem_madvise_elf_nondontneed_reject", "iFv",
         "ELF non-DONTNEED reject"},
        {"mem_madvise_ro_nondontneed_reject", "iFv",
         "read-only non-DONTNEED reject"},
    };
    size_t i;
    int (*mixed)(int);

    if (base == NULL || base[0] == '\0')
        base = "/tmp";
    snprintf(path, sizeof(path), "%s/weft-mem-edge-XXXXXX", base);
    fd = mkstemp(path);
    CHILD_REQUIRE(fd >= 0, "mkstemp");
    unlink(path);
    CHILD_REQUIRE(ftruncate(fd, 64 * 1024) == 0, "ftruncate");

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    for (i = 0; i < sizeof(simple) / sizeof(simple[0]); i++) {
        void *stub = g_api.dlsym_sig_fn(w, h, simple[i].sym, simple[i].sig);
        int (*fn)(void);
        int rc;
        CHILD_REQUIRE(stub != NULL, simple[i].sym);
        memcpy(&fn, &stub, sizeof(fn));
        rc = fn();
        if (rc != 0) {
            fprintf(stderr, "child FAIL: %s rc=%d\n", simple[i].label, rc);
            failures++;
        }
    }
    {
        void *stub = g_api.dlsym_sig_fn(w, h, "mem_madvise_unaligned_nondontneed",
                                        "iFi");
        int (*fn)(int);
        int rc;
        CHILD_REQUIRE(stub != NULL, "mem_madvise_unaligned_nondontneed");
        memcpy(&fn, &stub, sizeof(fn));
        rc = fn(sysconf(_SC_PAGESIZE) > 4096 ? 1 : 0);
        if (rc != 0) {
            fprintf(stderr,
                    "child FAIL: unaligned non-DONTNEED reject rc=%d\n", rc);
            failures++;
        }
    }
    {
        void *stub = g_api.dlsym_sig_fn(w, h, "mem_madvise_mixed_file",
                                        "iFi");
        int rc;
        CHILD_REQUIRE(stub != NULL, "mem_madvise_mixed_file");
        memcpy(&mixed, &stub, sizeof(mixed));
        rc = mixed(fd);
        if (rc != 0) {
            fprintf(stderr, "child FAIL: mixed file DONTNEED rc=%d\n", rc);
            failures++;
        }
    }
    {
        void *stub = g_api.dlsym_sig_fn(w, h,
                                        "mem_madvise_file_nondontneed_reject",
                                        "iFi");
        int (*fn)(int);
        int rc;
        CHILD_REQUIRE(stub != NULL, "mem_madvise_file_nondontneed_reject");
        memcpy(&fn, &stub, sizeof(fn));
        rc = fn(fd);
        if (rc != 0) {
            fprintf(stderr,
                    "child FAIL: file non-DONTNEED reject rc=%d\n", rc);
            failures++;
        }
    }
    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    close(fd);
    return failures == 0 ? 0 : 1;
}

/* Controlled 4 KiB host-page branch coverage. The child loads the engine and
 * guest with the real host page size, prepares all guest mappings, then
 * temporarily forces box64_pagesize only around individual a madvise calls
 * and restores it immediately afterwards. */
static int child_madvise_4k_branch(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    child_madv_fn madv;
    child_madv_fn pmadv;
    uint64_t (*map_anon)(uint64_t, int);
    int (*mprotect_fn)(uint64_t, uint64_t, int);
    int (*munmap_fn)(uint64_t, uint64_t);
    int (*fill_fn)(uint64_t, uint64_t, int);
    int (*all_eq_fn)(uint64_t, uint64_t, int);
    uint64_t (*elf_page_fn)(void);
    uint64_t (*map_file_fn)(int, uint64_t, uint64_t);
    uintptr_t ps_addr = 0;
    uintptr_t orig_ps;
    int symres;
    int failures = 0;
    const size_t page = 4096;
    const size_t len64k = 64 * 1024;
    uint64_t region = 0, shared_region = 0, file_region = 0;
    uint64_t elf_page = 0;
    unsigned char *host_map = NULL;
    char tmpl[512];
    const char *tmpbase = getenv("TMPDIR");
    int fd = -1;
    int rc;

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    if (h == NULL) {
        fprintf(stderr, "child FAIL: dlopen guest: %s\n",
                g_api.dlerror_fn ? g_api.dlerror_fn(w) : "(no dlerror)");
    }
    CHILD_REQUIRE(h != NULL, "dlopen guest");

#define WEFT_GET_4K_FN(var, sym, sig)                                       \
    do {                                                                    \
        stub = g_api.dlsym_sig_fn(w, h, (sym), (sig));                      \
        CHILD_REQUIRE(stub != NULL, "dlsym " sym);                          \
        memcpy(&(var), &stub, sizeof(var));                                 \
    } while (0)
    WEFT_GET_4K_FN(madv, "mem_madvise", "iFLLi");
    WEFT_GET_4K_FN(pmadv, "mem_posix_madvise", "iFLLi");
    WEFT_GET_4K_FN(map_anon, "mem_guest_map_anon", "LFLi");
    WEFT_GET_4K_FN(mprotect_fn, "mem_guest_mprotect", "iFLLi");
    WEFT_GET_4K_FN(munmap_fn, "mem_guest_munmap", "iFLL");
    WEFT_GET_4K_FN(fill_fn, "mem_guest_fill", "iFLLi");
    WEFT_GET_4K_FN(all_eq_fn, "mem_guest_all_eq", "iFLLi");
    WEFT_GET_4K_FN(elf_page_fn, "mem_guest_elf_page", "LFv");
    WEFT_GET_4K_FN(map_file_fn, "mem_guest_map_file", "LFiLL");
#undef WEFT_GET_4K_FN

    symres = find_engine_pagesize_addr(&ps_addr);
    if (symres < 0) {
        fprintf(stderr,
                "child FAIL: malformed engine ELF while locating "
                "box64_pagesize\n");
        g_api.dlclose_fn(w, h);
        g_api.unload(w);
        return 1;
    }
    if (symres == 0) {
        g_api.dlclose_fn(w, h);
        g_api.unload(w);
        return WEFT_TEST_SKIP_RETURN_CODE;
    }
    orig_ps = engine_pagesize_read(ps_addr);
    if (orig_ps != (uintptr_t)sysconf(_SC_PAGESIZE)) {
        fprintf(stderr,
                "child FAIL: engine box64_pagesize %lu != host page size %ld\n",
                (unsigned long)orig_ps, sysconf(_SC_PAGESIZE));
        failures++;
    }

    /* All guest mappings and mprotects happen before any forced pagesize. */
    region = map_anon(len64k, 0);
    CHILD_REQUIRE(region != 0, "guest map_anon");
    CHILD_REQUIRE(fill_fn(region, len64k, 0x5a) == 0, "guest fill");
    CHILD_REQUIRE(mprotect_fn(region + 4 * page, 4 * page, PROT_READ) == 0,
                  "guest mprotect partial read-only");

    /* Two-phase per-guest-page validation: a later read-only 16 KiB block
     * (four guest 4 KiB pages) rejects the whole range before any writable
     * earlier page is cleared. True single-4 KiB-subpage isolation is covered
     * by the normal 16 KiB path test mem_madvise_subpage_ro_reject (unit and
     * memory suite), not by this forced-pagesize block test. */
    rc = guest_madvise_with_forced_pagesize(ps_addr, 4096, madv, region,
                                            len64k, MADV_DONTNEED);
    if (rc != EPERM) {
        fprintf(stderr,
                "child FAIL: 4k partial-protection DONTNEED rc=%d "
                "(expected EPERM)\n", rc);
        failures++;
    }
    if (!all_eq_fn(region, len64k, 0x5a)) {
        fprintf(stderr,
                "child FAIL: 4k partial-protection DONTNEED cleared pages\n");
        failures++;
    }
    CHILD_REQUIRE(mprotect_fn(region + 4 * page, 4 * page,
                              PROT_READ | PROT_WRITE) == 0,
                  "guest mprotect restore rw");

    /* Legal private anonymous guest mapping clears to zero. */
    CHILD_REQUIRE(fill_fn(region, len64k, 0x5a) == 0, "guest refill");
    rc = guest_madvise_with_forced_pagesize(ps_addr, 4096, madv, region,
                                            len64k, MADV_DONTNEED);
    if (rc != 0) {
        fprintf(stderr, "child FAIL: 4k legal guest DONTNEED rc=%d\n", rc);
        failures++;
    }
    if (!all_eq_fn(region, len64k, 0)) {
        fprintf(stderr,
                "child FAIL: 4k legal guest DONTNEED did not zero pages\n");
        failures++;
    }

    /* Host private mapping must be rejected without content changes for
     * both madvise and posix_madvise, including non-DONTNEED advice. */
    host_map = (unsigned char *)mmap(NULL, len64k, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHILD_REQUIRE(host_map != MAP_FAILED, "host private mmap");
    fill_pattern(host_map, len64k, 0x77);
    rc = guest_madvise_with_forced_pagesize(
        ps_addr, 4096, madv, (uint64_t)(uintptr_t)host_map, len64k,
        MADV_DONTNEED);
    if (rc != EPERM) {
        fprintf(stderr,
                "child FAIL: 4k host DONTNEED rc=%d (expected EPERM)\n", rc);
        failures++;
    }
    rc = guest_madvise_with_forced_pagesize(
        ps_addr, 4096, madv, (uint64_t)(uintptr_t)host_map, len64k,
        MADV_WILLNEED);
    if (rc != EPERM) {
        fprintf(stderr,
                "child FAIL: 4k host WILLNEED rc=%d (expected EPERM)\n", rc);
        failures++;
    }
    rc = guest_madvise_with_forced_pagesize(
        ps_addr, 4096, pmadv, (uint64_t)(uintptr_t)host_map, len64k,
        POSIX_MADV_DONTNEED);
    if (rc != EPERM) {
        fprintf(stderr,
                "child FAIL: 4k host posix_madvise rc=%d (expected EPERM)\n",
                rc);
        failures++;
    }
    if (check_pattern(host_map, len64k, 0x77) != 0) {
        fprintf(stderr, "child FAIL: 4k host mapping content changed\n");
        failures++;
    }

    /* Shared guest mapping keeps contents on DONTNEED. */
    shared_region = map_anon(len64k, 1);
    CHILD_REQUIRE(shared_region != 0, "guest shared map_anon");
    CHILD_REQUIRE(fill_fn(shared_region, len64k, 0xa5) == 0,
                  "guest shared fill");
    rc = guest_madvise_with_forced_pagesize(ps_addr, 4096, madv,
                                            shared_region, len64k,
                                            MADV_DONTNEED);
    if (rc != 0) {
        fprintf(stderr, "child FAIL: 4k guest shared DONTNEED rc=%d\n", rc);
        failures++;
    }
    if (!all_eq_fn(shared_region, len64k, 0xa5)) {
        fprintf(stderr,
                "child FAIL: 4k guest shared DONTNEED changed contents\n");
        failures++;
    }

    /* ELF mapping rejects with the validation error code. */
    elf_page = elf_page_fn();
    CHILD_REQUIRE(elf_page != 0, "guest elf page");
    rc = guest_madvise_with_forced_pagesize(ps_addr, 4096, madv, elf_page,
                                            page, MADV_DONTNEED);
    if (rc != EPERM) {
        fprintf(stderr,
                "child FAIL: 4k guest ELF DONTNEED rc=%d (expected EPERM)\n",
                rc);
        failures++;
    }

    /* Mixed anonymous/file mapping rejects and leaves both regions intact. */
    if (tmpbase == NULL || tmpbase[0] == '\0')
        tmpbase = "/tmp";
    snprintf(tmpl, sizeof(tmpl), "%s/weft-mem-4k-XXXXXX", tmpbase);
    fd = mkstemp(tmpl);
    CHILD_REQUIRE(fd >= 0, "mkstemp");
    unlink(tmpl);
    CHILD_REQUIRE(ftruncate(fd, 64 * 1024) == 0, "ftruncate");
    file_region = map_anon(128 * 1024, 0);
    CHILD_REQUIRE(file_region != 0, "guest file region map_anon");
    CHILD_REQUIRE(fill_fn(file_region, 128 * 1024, 0x5a) == 0,
                  "guest file region fill");
    CHILD_REQUIRE(map_file_fn(fd, file_region + 0x4000, 0x4000) ==
                      file_region + 0x4000,
                  "guest map file fixed");
    CHILD_REQUIRE(fill_fn(file_region + 0x4000, 0x4000, 0xaa) == 0,
                  "guest file fixed fill");
    rc = guest_madvise_with_forced_pagesize(ps_addr, 4096, madv,
                                            file_region + 0x1000, 0x10000,
                                            MADV_DONTNEED);
    if (rc != EPERM) {
        fprintf(stderr,
                "child FAIL: 4k mixed file DONTNEED rc=%d (expected EPERM)\n",
                rc);
        failures++;
    }
    if (!all_eq_fn(file_region + 0x1000, 0x3000, 0x5a) ||
        !all_eq_fn(file_region + 0x4000, 0x4000, 0xaa)) {
        fprintf(stderr,
                "child FAIL: 4k mixed file DONTNEED changed contents\n");
        failures++;
    }

    /* Unsupported page sizes (including non-power-of-two 4K multiples) fail
     * closed explicitly (EINVAL) for DONTNEED and non-DONTNEED advice. */
    {
        static const uintptr_t bad_pagesizes[] = { 0, 2048, 6000, 12288,
                                                   20480 };
        static const int bad_advices[] = { MADV_DONTNEED, MADV_NORMAL,
                                           MADV_WILLNEED };
        size_t i;
        size_t a;
        for (i = 0; i < sizeof(bad_pagesizes) / sizeof(bad_pagesizes[0]);
             i++) {
            for (a = 0; a < sizeof(bad_advices) / sizeof(bad_advices[0]);
                 a++) {
                CHILD_REQUIRE(fill_fn(region, len64k, 0x3c) == 0,
                              "guest fail-closed fill");
                rc = guest_madvise_with_forced_pagesize(
                    ps_addr, bad_pagesizes[i], madv, region, len64k,
                    bad_advices[a]);
                if (rc != EINVAL) {
                    fprintf(stderr,
                            "child FAIL: pagesize %lu advice %d rc=%d "
                            "(expected EINVAL)\n",
                            (unsigned long)bad_pagesizes[i], bad_advices[a],
                            rc);
                    failures++;
                }
                if (!all_eq_fn(region, len64k, 0x3c)) {
                    fprintf(stderr,
                            "child FAIL: pagesize %lu advice %d changed "
                            "guest pages\n",
                            (unsigned long)bad_pagesizes[i], bad_advices[a]);
                    failures++;
                }
            }
        }
    }

    /* On a real 16 KiB host page, a guest range not aligned to a host page
     * must fail closed for non-DONTNEED advice without touching contents. */
    if (orig_ps > 4096) {
        static const int unaligned_advices[] = { MADV_NORMAL, MADV_WILLNEED };
        size_t a;
        for (a = 0; a < sizeof(unaligned_advices) /
                            sizeof(unaligned_advices[0]);
             a++) {
            CHILD_REQUIRE(fill_fn(region, len64k, 0x11) == 0,
                          "guest unaligned fill");
            rc = madv(region + page, page, unaligned_advices[a]);
            if (rc != EINVAL) {
                fprintf(stderr,
                        "child FAIL: unaligned host-page advice %d rc=%d "
                        "(expected EINVAL)\n",
                        unaligned_advices[a], rc);
                failures++;
            }
            if (!all_eq_fn(region, len64k, 0x11)) {
                fprintf(stderr,
                        "child FAIL: unaligned host-page advice %d changed "
                        "contents\n", unaligned_advices[a]);
                failures++;
            }
        }
    }

    /* Legal aligned non-DONTNEED guest advice still succeeds and does not
     * alter contents. */
    CHILD_REQUIRE(fill_fn(region, len64k, 0x11) == 0, "guest advice fill");
    rc = guest_madvise_with_forced_pagesize(ps_addr, 4096, madv, region,
                                            len64k, MADV_NORMAL);
    if (rc != 0) {
        fprintf(stderr, "child FAIL: 4k guest MADV_NORMAL rc=%d\n", rc);
        failures++;
    }
    rc = guest_madvise_with_forced_pagesize(ps_addr, 4096, pmadv, region,
                                            len64k, POSIX_MADV_WILLNEED);
    if (rc != 0) {
        fprintf(stderr,
                "child FAIL: 4k guest POSIX_MADV_WILLNEED rc=%d\n", rc);
        failures++;
    }
    if (!all_eq_fn(region, len64k, 0x11)) {
        fprintf(stderr,
                "child FAIL: 4k non-DONTNEED changed guest contents\n");
        failures++;
    }

    if (engine_pagesize_read(ps_addr) != orig_ps) {
        fprintf(stderr,
                "child FAIL: box64_pagesize not restored after madvise\n");
        failures++;
    }

    munmap(host_map, len64k);
    if (fd >= 0)
        close(fd);
    (void)munmap_fn(region, len64k);
    (void)munmap_fn(shared_region, len64k);
    (void)munmap_fn(file_region, 128 * 1024);
    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    return failures == 0 ? 0 : 1;
}

static int run_madvise_4k_child_mode(void)
{
    const char *guest = getenv("WEFT_MEMORY_4K_GUEST");
    const char *log_path = getenv("WEFT_MEMORY_4K_LOG");
    struct integ_args args;

    if (!guest || !guest[0] || !log_path || !log_path[0]) {
        fprintf(stderr, "FAIL runtime.memory: missing 4k child environment\n");
        return 1;
    }
    if (!load_api()) {
        fprintf(stderr, "FAIL runtime.memory: cannot load API in 4k child\n");
        return 1;
    }
    args.guest = guest;
    args.log_path = log_path;
    return child_madvise_4k_branch(&args);
}

static void test_madvise_4k_branch(const char *guest_so,
                                   const char *log_path)
{
    char self[1024];
    ssize_t self_len;
    pid_t pid;
    int status = 0;

    (void)log_path;
    self_len = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (self_len <= 0 || (size_t)self_len >= sizeof(self) - 1) {
        fprintf(stderr, "FAIL runtime.memory: cannot resolve test executable\n");
        g_fail++;
        return;
    }
    self[self_len] = '\0';
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (pid < 0) {
        fprintf(stderr, "FAIL runtime.memory: fork for 4k branch failed\n");
        g_fail++;
        return;
    }
    if (pid == 0) {
        setenv("WEFT_MEMORY_4K_CHILD", "1", 1);
        setenv("WEFT_MEMORY_4K_GUEST", guest_so, 1);
        setenv("WEFT_MEMORY_4K_LOG", log_path, 1);
        execl(self, self, (char *)NULL);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            status = -1;
            break;
        }
    }
    if (status != -1 && WIFEXITED(status) &&
        WEXITSTATUS(status) == WEFT_TEST_SKIP_RETURN_CODE) {
        printf("[SKIP] runtime.memory.4k_branch: engine has no .symtab "
               "(stripped build)\n");
        g_skipped++;
        return;
    }
    CHECK(status != -1);
    CHECK(WIFEXITED(status) == 1);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static int child_brk_fixed_remap(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(int64_t, uintptr_t);
    uint64_t old = 0;
    uint64_t target;
    size_t i;
    int rc;

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "mem_brk_fixed_remap_shrink", "iFlL");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_brk_fixed_remap_shrink");
    memcpy(&fn, &stub, sizeof(fn));
    rc = fn(64 * 1024, (uintptr_t)&old);
    CHILD_REQUIRE(rc == 0, "fixed remap shrink probe");
    target = old + 0x4000u;
    CHILD_REQUIRE(maps_perms_ok(target, 0x4000u, "r--p"),
                  "remapped brk page lost read-only protection");
    for (i = 0; i < 0x4000u; i++) {
        unsigned char got =
            *(volatile unsigned char *)(uintptr_t)(target + i);
        CHILD_REQUIRE(got == (unsigned char)(0x70u + i * 13u),
                      "remapped brk page content changed");
    }
    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    return 0;
}

struct brk_probe_arg {
    const char *guest;
    const char *log_path;
    int mode; /* 0 = current-end probe, 1 = access after grow/shrink */
    int write_flag;
    uint64_t offset;
    int64_t grow;
    uintptr_t marker;
};

static int wait_limited(pid_t pid, int *status);

static int child_brk_probe(void *arg)
{
    struct brk_probe_arg *ba = (struct brk_probe_arg *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int rc;

    default_cfg(&cfg);
    cfg.log_path = ba->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, ba->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    if (ba->mode == 0) {
        int (*fn)(int, uint64_t, uintptr_t);
        stub = g_api.dlsym_sig_fn(w, h, "mem_brk_probe", "iFiLL");
        CHILD_REQUIRE(stub != NULL, "dlsym mem_brk_probe");
        memcpy(&fn, &stub, sizeof(fn));
        rc = fn(ba->write_flag, ba->offset, ba->marker);
    } else {
        int (*fn)(int64_t, int, uintptr_t);
        stub = g_api.dlsym_sig_fn(w, h, "mem_brk_grow_shrink_access", "iFliL");
        CHILD_REQUIRE(stub != NULL, "dlsym mem_brk_grow_shrink_access");
        memcpy(&fn, &stub, sizeof(fn));
        rc = fn(ba->grow, ba->write_flag, ba->marker);
    }
    if (rc < 0) {
        fprintf(stderr, "child FAIL: brk probe fixture returned %d\n", rc);
        _exit(1);
    }
    fprintf(stderr,
            "child FAIL: guest access outside current brk succeeded without "
            "fault (rc=%d, mode=%d write=%d offset=0x%llx grow=%lld)\n",
            rc, ba->mode, ba->write_flag,
            (unsigned long long)ba->offset, (long long)ba->grow);
    _exit(1);
}

static int child_brk_grow_legal(void *arg)
{
    struct integ_args *a = (struct integ_args *)arg;
    weft_config cfg;
    weft_ctx *w;
    void *h, *stub;
    int (*fn)(int64_t);
    int rc;

    default_cfg(&cfg);
    cfg.log_path = a->log_path;
    w = g_api.load(&cfg);
    CHILD_REQUIRE(w != NULL, "weft_load");
    h = g_api.dlopen_fn(w, a->guest, RTLD_NOW);
    CHILD_REQUIRE(h != NULL, "dlopen guest");
    stub = g_api.dlsym_sig_fn(w, h, "mem_brk_grow_probe", "iFl");
    CHILD_REQUIRE(stub != NULL, "dlsym mem_brk_grow_probe");
    memcpy(&fn, &stub, sizeof(fn));
    rc = fn(3 * 4096 + 123);
    if (rc != 0) {
        fprintf(stderr,
                "child FAIL: legal multi-page/non-aligned brk grow/shrink "
                "failed rc=%d\n", rc);
        _exit(1);
    }
    g_api.dlclose_fn(w, h);
    CHILD_REQUIRE(g_api.unload(w) == WEFT_OK, "unload");
    return 0;
}

static int run_child_fault(int (*fn)(void *), void *arg)
{
    struct brk_probe_arg *ba = (struct brk_probe_arg *)arg;
    long ps = sysconf(_SC_PAGESIZE);
    unsigned char *marker;
    pid_t pid;
    int status = 0;
    int wait_rc;
    unsigned char ready;

    if (ps <= 0)
        return 0;
    marker = (unsigned char *)mmap(NULL, (size_t)ps,
                                   PROT_READ | PROT_WRITE,
                                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (marker == MAP_FAILED)
        return 0;
    __atomic_store_n(marker, 0, __ATOMIC_RELEASE);
    ba->marker = (uintptr_t)marker;
    fflush(stdout);
    pid = fork();
    if (pid < 0) {
        munmap(marker, (size_t)ps);
        ba->marker = 0;
        return 0;
    }
    if (pid == 0) {
        int rc = fn(arg);
        _exit(rc == 0 ? 0 : 1);
    }
    wait_rc = wait_limited(pid, &status);
    ready = __atomic_load_n(marker, __ATOMIC_ACQUIRE);
    munmap(marker, (size_t)ps);
    ba->marker = 0;
    if (wait_rc != 0)
        return 0;
    if (!WIFSIGNALED(status) ||
        (WTERMSIG(status) != SIGSEGV && WTERMSIG(status) != SIGBUS))
        return 0;
    if (ready != 0xa5) {
        fprintf(stderr,
                "child FAIL runtime.memory: brk target probe did not set the "
                "readiness marker before terminal signal %d (setup/engine "
                "crash must not count as PASS)\n", WTERMSIG(status));
        return 0;
    }
    return 1;
}

static int wait_limited(pid_t pid, int *status)
{
    struct timespec start, now;
    struct timespec pause_ts = {0, 10 * 1000 * 1000};
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid)
            return 0;
        if (r < 0)
            return -1;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) >= 15) {
            kill(pid, SIGKILL);
            waitpid(pid, status, 0);
            return 1;
        }
        nanosleep(&pause_ts, NULL);
    }
}

static int run_child(int (*fn)(void *), void *arg, int expected_signal)
{
    pid_t pid;
    int status = 0;
    fflush(stdout);
    pid = fork();
    if (pid < 0)
        return 0;
    if (pid == 0) {
        int rc = fn(arg);
        _exit(rc == 0 ? 0 : 1);
    }
    if (wait_limited(pid, &status) != 0)
        return 0;
    if (expected_signal > 0)
        return WIFSIGNALED(status) && WTERMSIG(status) == expected_signal;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int main(void)
{
    const char *child_4k = getenv("WEFT_MEMORY_4K_CHILD");
    if (child_4k != NULL && child_4k[0] != '\0' &&
        strcmp(child_4k, "0") != 0)
        return run_madvise_4k_child_mode();

    test_ranges_and_alignment();
    test_parse_maps_and_classify();
    test_mmap_fixed_decisions();
    test_ownership_diagnostics_and_concurrency();
    test_concurrency();

    if (!load_api()) {
        fprintf(stderr, "FAIL: cannot load libweft.so API from build dir\n");
        return 1;
    }

    {
        char tmp_template[512];
        char *tmpdir;
        char guest_src[512], guest_so[512], log_path[512];
        char cmd[2048];
        struct integ_args args;
        int executable = 1;
        char skip_reason[512];

        if (!make_mem_tmpdir(tmp_template, sizeof(tmp_template),
                             "weft-mem-unit")) {
            fprintf(stderr, "FAIL: mkdtemp under TMPDIR: %s\n",
                    strerror(errno));
            return 1;
        }
        tmpdir = tmp_template;
        if (!test_engine_available(skip_reason, sizeof(skip_reason))) {
            printf("[SKIP] runtime.memory: %s\n", skip_reason);
            g_skipped++;
            executable = 0;
        } else if (!test_zig_available()) {
            printf("[SKIP] runtime.memory: zig not available (set "
                   "WEFT_FORCE_NO_ZIG to force)\n");
            g_skipped++;
            executable = 0;
        }
        snprintf(guest_src, sizeof(guest_src), "%s/guest_mem.c", tmpdir);
        snprintf(guest_so, sizeof(guest_so), "%s/guest_mem.so", tmpdir);
        snprintf(log_path, sizeof(log_path), "%s/crash.log", tmpdir);
        if (executable) {
        {
            FILE *f = fopen(guest_src, "w");
            if (!f) {
                fprintf(stderr, "FAIL: cannot create guest source\n");
                cleanup_mem_tmpdir();
                return 1;
            }
            fputs("#define _GNU_SOURCE\n"
                  "#include <errno.h>\n"
                  "#include <stdint.h>\n"
                  "#include <stdlib.h>\n"
                  "#include <string.h>\n"
                  "#include <sys/mman.h>\n"
                  "#include <unistd.h>\n"
                  "#define EXPORT __attribute__((visibility(\"default\")))\n"
                  "EXPORT int mem_try_map_fixed(uintptr_t addr, size_t len) {\n"
                  "    void *p = mmap((void*)addr, len, PROT_READ|PROT_WRITE,\n"
                  "                    MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED, -1, 0);\n"
                  "    if (p == MAP_FAILED) { int e = errno; return e ? -e : -1; }\n"
                  "    memset(p, 0x41, len < 64 ? len : 64);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_remap_own_fixed(uintptr_t ignored, size_t len) {\n"
                  "    void *p = mmap(NULL, len, PROT_READ|PROT_WRITE,\n"
                  "                   MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "    void *q;\n"
                  "    (void)ignored;\n"
                  "    if (p == MAP_FAILED) return -100 - errno;\n"
                  "    ((unsigned char*)p)[0] = 0x11;\n"
                  "    q = mmap(p, len, PROT_READ|PROT_WRITE,\n"
                  "             MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED, -1, 0);\n"
                  "    if (q != p) { int e = errno; munmap(p, len); return -200 - e; }\n"
                  "    ((unsigned char*)p)[0] = 0x22;\n"
                  "    munmap(p, len);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_guest_alloc_stress(int iterations, uintptr_t lo, uintptr_t hi) {\n"
                  "    for (int i = 0; i < iterations; i++) {\n"
                  "        size_t sz = 64 + (size_t)(i % 1024);\n"
                  "        unsigned char *p = malloc(sz);\n"
                  "        unsigned char *m;\n"
                  "        if (!p) return -1;\n"
                  "        if ((uintptr_t)p < hi && (uintptr_t)p + sz > lo) { free(p); return -2; }\n"
                  "        for (size_t j = 0; j < sz; j++) p[j] = (unsigned char)(i + j);\n"
                  "        for (size_t j = 0; j < sz; j++) if (p[j] != (unsigned char)(i + j)) { free(p); return -3; }\n"
                  "        free(p);\n"
                  "        m = mmap(NULL, 65536, PROT_READ|PROT_WRITE,\n"
                  "                 MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "        if (m == MAP_FAILED) return -4;\n"
                  "        if ((uintptr_t)m < hi && (uintptr_t)m + 65536 > lo) { munmap(m, 65536); return -5; }\n"
                  "        ((unsigned char*)m)[0] = 0x5a;\n"
                  "        if (munmap(m, 65536) != 0) return -6;\n"
                  "    }\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT uint64_t mem_stack_addr(void) {\n"
                  "    volatile unsigned char c = 1;\n"
                  "    return (uint64_t)(uintptr_t)&c;\n"
                  "}\n"
                  "EXPORT uint64_t mem_alloc_probe(size_t size) {\n"
                  "    unsigned char *p = malloc(size ? size : 64);\n"
                  "    if (!p) return 0;\n"
                  "    memset(p, 0x5c, size ? size : 64);\n"
                  "    return (uint64_t)(uintptr_t)p;\n"
                  "}\n"
                  "EXPORT void mem_free_probe(void *p) { free(p); }\n"
                  "EXPORT int mem_access_illegal(uintptr_t addr) {\n"
                  "    volatile unsigned char *p = (volatile unsigned char*)addr;\n"
                  "    *p = 0x5a;\n"
                  "    return *p;\n"
                  "}\n"
                  "EXPORT int mem_madvise(uintptr_t addr, size_t len, int advice) {\n"
                  "    errno = 0;\n"
                  "    if (madvise((void*)addr, len, advice) != 0)\n"
                  "        return errno ? errno : 1;\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_posix_madvise(uintptr_t addr, size_t len, int advice) {\n"
                  "    return posix_madvise((void*)addr, len, advice);\n"
                  "}\n"
                  "EXPORT int mem_guest_madvise_check(void) {\n"
                  "    size_t len = 64 * 1024, i;\n"
                  "    unsigned char *p = (unsigned char*)mmap(NULL, len,\n"
                  "        PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "    if (p == MAP_FAILED) return -errno;\n"
                  "    for (i = 0; i < len; i++) p[i] = (unsigned char)(i + 0x31);\n"
                  "    if (madvise(p, len, MADV_DONTNEED) != 0) {\n"
                  "        int e = errno ? errno : 1; munmap(p, len); return -e;\n"
                  "    }\n"
                  "    for (i = 0; i < len; i++) if (p[i] != 0) { munmap(p, len); return -2; }\n"
                  "    munmap(p, len);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_brk_fixed_remap_shrink(int64_t grow, uintptr_t out_old) {\n"
                  "    void *old, *grown, *q;\n"
                  "    uintptr_t target;\n"
                  "    size_t i;\n"
                  "    if (grow <= 0 || out_old == 0) return -1;\n"
                  "    old = sbrk(0);\n"
                  "    if (old == (void*)-1) return -2;\n"
                  "    grown = sbrk((intptr_t)grow);\n"
                  "    if (grown == (void*)-1) return -3;\n"
                  "    target = (uintptr_t)old + 0x4000u;\n"
                  "    q = mmap((void*)target, 0x4000u, PROT_READ|PROT_WRITE,\n"
                  "             MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED, -1, 0);\n"
                  "    if (q == MAP_FAILED) { int e = errno; (void)sbrk(-(intptr_t)grow); return -(10+e); }\n"
                  "    if (q != (void*)target) { (void)sbrk(-(intptr_t)grow); return -4; }\n"
                  "    for (i = 0; i < 0x4000u; i++) ((unsigned char*)q)[i] = (unsigned char)(0x70u + i * 13u);\n"
                  "    if (mprotect(q, 0x4000u, PROT_READ) != 0) {\n"
                  "        int e = errno;\n"
                  "        (void)sbrk(-(intptr_t)grow);\n"
                  "        return -(60+e);\n"
                  "    }\n"
                  "    if (sbrk(-(intptr_t)grow) == (void*)-1) return -5;\n"
                  "    *(uint64_t*)out_old = (uint64_t)(uintptr_t)old;\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_madvise_advice_edge(void) {\n"
                  "    const size_t len = 64 * 1024;\n"
                  "    unsigned char *p = (unsigned char*)mmap(NULL, len, PROT_READ|PROT_WRITE,\n"
                  "        MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "    if (p == MAP_FAILED) return -1;\n"
                  "    errno = 0;\n"
                  "    if (madvise(p, 0, 0x7fffffff) == 0 || errno != EINVAL) { munmap(p, len); return -2; }\n"
                  "    errno = 0;\n"
                  "    if (madvise(p, 0, MADV_DONTNEED) != 0) { munmap(p, len); return -3; }\n"
                  "#ifdef MADV_DONTNEED_LOCKED\n"
                  "    errno = 0;\n"
                  "    if (madvise(p, 0, MADV_DONTNEED_LOCKED) != 0) { munmap(p, len); return -4; }\n"
                  "#endif\n"
                  "    munmap(p, len);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_madvise_dontneed_locked_partial(void) {\n"
                  "#ifdef MADV_DONTNEED_LOCKED\n"
                  "    const size_t len = 64 * 1024;\n"
                  "    unsigned char *p = (unsigned char*)mmap(NULL, len, PROT_READ|PROT_WRITE,\n"
                  "        MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "    size_t i;\n"
                  "    if (p == MAP_FAILED) return -1;\n"
                  "    for (i = 0; i < len; i++) p[i] = (unsigned char)(0x5au ^ (unsigned char)(i * 7u));\n"
                  "    if (madvise(p + 4096, 4096, MADV_DONTNEED_LOCKED) != 0) {\n"
                  "        int e = errno; munmap(p, len); return -(100+e);\n"
                  "    }\n"
                  "    for (i = 4096; i < 8192; i++) if (p[i] != 0) { munmap(p, len); return -2; }\n"
                  "    for (i = 0; i < len; i++) {\n"
                  "        if (i >= 4096 && i < 8192) continue;\n"
                  "        if (p[i] != (unsigned char)(0x5au ^ (unsigned char)(i * 7u))) { munmap(p, len); return -3; }\n"
                  "    }\n"
                  "    munmap(p, len);\n"
                  "#endif\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_madvise_shared_dontneed(void) {\n"
                  "    const size_t len = 64 * 1024;\n"
                  "    unsigned char *p = (unsigned char*)mmap(NULL, len, PROT_READ|PROT_WRITE,\n"
                  "        MAP_SHARED|MAP_ANONYMOUS, -1, 0);\n"
                  "    size_t i;\n"
                  "    if (p == MAP_FAILED) return -1;\n"
                  "    for (i = 0; i < len; i++) p[i] = (unsigned char)(0xa5u ^ (unsigned char)(i * 3u));\n"
                  "    if (madvise(p + 4096, 4096, MADV_DONTNEED) != 0) {\n"
                  "        int e = errno; munmap(p, len); return -(20+e);\n"
                  "    }\n"
                  "    for (i = 0; i < len; i++)\n"
                  "        if (p[i] != (unsigned char)(0xa5u ^ (unsigned char)(i * 3u))) { munmap(p, len); return -2; }\n"
                  "    if (madvise(p, len, MADV_DONTNEED) != 0) {\n"
                  "        int e = errno; munmap(p, len); return -(30+e);\n"
                  "    }\n"
                  "    for (i = 0; i < len; i++)\n"
                  "        if (p[i] != (unsigned char)(0xa5u ^ (unsigned char)(i * 3u))) { munmap(p, len); return -3; }\n"
                  "    munmap(p, len);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_madvise_mixed_file(int fd) {\n"
                  "    const size_t len = 128 * 1024;\n"
                  "    unsigned char *p = (unsigned char*)mmap(NULL, len, PROT_READ|PROT_WRITE,\n"
                  "        MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "    void *q;\n"
                  "    size_t i;\n"
                  "    int e;\n"
                  "    if (p == MAP_FAILED) return -1;\n"
                  "    for (i = 0; i < len; i++) p[i] = 0x5a;\n"
                  "    q = mmap(p + 0x4000, 0x4000, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_FIXED, fd, 0);\n"
                  "    if (q == MAP_FAILED) { e = errno; munmap(p, len); return -(100+e); }\n"
                  "    if (q != p + 0x4000) { munmap(p, len); return -5; }\n"
                  "    for (i = 0; i < 0x4000; i++) ((unsigned char*)q)[i] = 0xaa;\n"
                  "    errno = 0;\n"
                  "    if (madvise(p + 0x1000, 0x10000, MADV_DONTNEED) == 0) { munmap(p, len); return -6; }\n"
                  "    e = errno;\n"
                  "    if (e != EPERM) { munmap(p, len); return -7; }\n"
                  "    if (p[0x1000] != 0x5a) { munmap(p, len); return -8; }\n"
                  "    if (p[0x4000] != 0xaa || p[0x4fff] != 0xaa) { munmap(p, len); return -9; }\n"
                  "    munmap(p, len);\n"
                  "    return 0;\n"
                  "}\n"
                  "static int mem_elf_probe_target(void) { return 0x1234; }\n"
                  "EXPORT int mem_madvise_elf_reject(void) {\n"
                  "    uintptr_t page = (uintptr_t)&mem_elf_probe_target & ~(uintptr_t)(4096 - 1);\n"
                  "    errno = 0;\n"
                  "    if (madvise((void*)page, 4096, MADV_DONTNEED) == 0) return -1;\n"
                  "    if (errno != EPERM) return -2;\n"
                  "    if (mem_elf_probe_target() != 0x1234) return -3;\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_madvise_subpage_ro_reject(void) {\n"
                  "    const size_t len = 64 * 1024;\n"
                  "    unsigned char *p = (unsigned char*)mmap(NULL, len,\n"
                  "        PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "    size_t i;\n"
                  "    if (p == MAP_FAILED) return -1;\n"
                  "    for (i = 0; i < len; i++) p[i] = 0x5a;\n"
                  "    if (mprotect(p + 4096, 4096, PROT_READ) != 0) {\n"
                  "        int e = errno; munmap(p, len); return -(10+e);\n"
                  "    }\n"
                  "    errno = 0;\n"
                  "    if (madvise(p, len, MADV_DONTNEED) == 0) { munmap(p, len); return -2; }\n"
                  "    if (errno != EPERM) { munmap(p, len); return -3; }\n"
                  "    for (i = 0; i < len; i++) if (p[i] != 0x5a) { munmap(p, len); return -4; }\n"
                  "    munmap(p, len);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_madvise_unaligned_nondontneed(int require_einval) {\n"
                  "    const size_t len = 64 * 1024;\n"
                  "    unsigned char *p = (unsigned char*)mmap(NULL, len,\n"
                  "        PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "    const int advs[2] = { MADV_NORMAL, MADV_WILLNEED };\n"
                  "    int a;\n"
                  "    size_t i;\n"
                  "    if (p == MAP_FAILED) return -1;\n"
                  "    for (i = 0; i < len; i++) p[i] = 0x5a;\n"
                  "    if (require_einval) {\n"
                  "        for (a = 0; a < 2; a++) {\n"
                  "            errno = 0;\n"
                  "            if (madvise(p + 4096, 4096, advs[a]) == 0) { munmap(p, len); return -2; }\n"
                  "            if (errno != EINVAL) { munmap(p, len); return -3; }\n"
                  "            for (i = 0; i < len; i++) if (p[i] != 0x5a) { munmap(p, len); return -4; }\n"
                  "        }\n"
                  "    }\n"
                  "    munmap(p, len);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_madvise_elf_nondontneed_reject(void) {\n"
                  "    uintptr_t page = (uintptr_t)&mem_elf_probe_target & ~(uintptr_t)(4096 - 1);\n"
                  "    const int advs[2] = { MADV_NORMAL, MADV_WILLNEED };\n"
                  "    int a;\n"
                  "    for (a = 0; a < 2; a++) {\n"
                  "        errno = 0;\n"
                  "        if (madvise((void*)page, 4096, advs[a]) == 0) return -1;\n"
                  "        if (errno != EPERM) return -2;\n"
                  "        if (mem_elf_probe_target() != 0x1234) return -3;\n"
                  "    }\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_madvise_ro_nondontneed_reject(void) {\n"
                  "    const size_t len = 64 * 1024;\n"
                  "    unsigned char *p = (unsigned char*)mmap(NULL, len,\n"
                  "        PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "    const int advs[2] = { MADV_NORMAL, MADV_WILLNEED };\n"
                  "    int a;\n"
                  "    size_t i;\n"
                  "    if (p == MAP_FAILED) return -1;\n"
                  "    for (i = 0; i < len; i++) p[i] = 0x5a;\n"
                  "    if (mprotect(p, 4096, PROT_READ) != 0) { int e = errno; munmap(p, len); return -(10+e); }\n"
                  "    for (a = 0; a < 2; a++) {\n"
                  "        errno = 0;\n"
                  "        if (madvise(p, len, advs[a]) == 0) { munmap(p, len); return -2; }\n"
                  "        if (errno != EPERM) { munmap(p, len); return -3; }\n"
                  "        for (i = 0; i < len; i++) if (p[i] != 0x5a) { munmap(p, len); return -4; }\n"
                  "    }\n"
                  "    munmap(p, len);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_madvise_file_nondontneed_reject(int fd) {\n"
                  "    const size_t len = 128 * 1024;\n"
                  "    unsigned char *p = (unsigned char*)mmap(NULL, len,\n"
                  "        PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n"
                  "    const int advs[2] = { MADV_NORMAL, MADV_WILLNEED };\n"
                  "    void *q;\n"
                  "    int a;\n"
                  "    if (p == MAP_FAILED) return -1;\n"
                  "    q = mmap(p + 0x4000, 0x4000, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_FIXED, fd, 0);\n"
                  "    if (q == MAP_FAILED) { int e = errno; munmap(p, len); return -(20+e); }\n"
                  "    if (q != p + 0x4000) { munmap(p, len); return -5; }\n"
                  "    memset(q, 0xaa, 0x4000);\n"
                  "    for (a = 0; a < 2; a++) {\n"
                  "        errno = 0;\n"
                  "        if (madvise(p + 0x4000, 0x4000, advs[a]) == 0) { munmap(p, len); return -2; }\n"
                  "        if (errno != EPERM) { munmap(p, len); return -3; }\n"
                  "        if (p[0x4000] != 0xaa || p[0x7fff] != 0xaa) { munmap(p, len); return -4; }\n"
                  "    }\n"
                  "    munmap(p, len);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT uint64_t mem_guest_map_anon(uint64_t len, int shared) {\n"
                  "    int flags = (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANONYMOUS;\n"
                  "    void *p = mmap(NULL, (size_t)len, PROT_READ|PROT_WRITE, flags, -1, 0);\n"
                  "    if (p == MAP_FAILED) return 0;\n"
                  "    return (uint64_t)(uintptr_t)p;\n"
                  "}\n"
                  "EXPORT int mem_guest_mprotect(uint64_t addr, uint64_t len, int prot) {\n"
                  "    return mprotect((void*)(uintptr_t)addr, (size_t)len, prot);\n"
                  "}\n"
                  "EXPORT int mem_guest_munmap(uint64_t addr, uint64_t len) {\n"
                  "    return munmap((void*)(uintptr_t)addr, (size_t)len);\n"
                  "}\n"
                  "EXPORT int mem_guest_fill(uint64_t addr, uint64_t len, int value) {\n"
                  "    memset((void*)(uintptr_t)addr, value, (size_t)len);\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_guest_all_eq(uint64_t addr, uint64_t len, int value) {\n"
                  "    const unsigned char *p = (const unsigned char*)(uintptr_t)addr;\n"
                  "    for (size_t i = 0; i < (size_t)len; i++)\n"
                  "        if (p[i] != (unsigned char)value) return 0;\n"
                  "    return 1;\n"
                  "}\n"
                  "EXPORT uint64_t mem_guest_elf_page(void) {\n"
                  "    return (uint64_t)((uintptr_t)&mem_elf_probe_target & ~(uintptr_t)(4096 - 1));\n"
                  "}\n"
                  "EXPORT uint64_t mem_guest_map_file(int fd, uint64_t addr, uint64_t len) {\n"
                  "    void *q = mmap((void*)(uintptr_t)addr, (size_t)len, PROT_READ|PROT_WRITE,\n"
                  "                   MAP_PRIVATE|MAP_FIXED, fd, 0);\n"
                  "    if (q == MAP_FAILED) return 0;\n"
                  "    return (uint64_t)(uintptr_t)q;\n"
                  "}\n"
                  "EXPORT int mem_brk_probe(int write_flag, uint64_t offset, uintptr_t marker) {\n"
                  "    uintptr_t cur = (uintptr_t)sbrk(0);\n"
                  "    volatile unsigned char *p;\n"
                  "    if (cur == (uintptr_t)-1 || cur == 0) return -1;\n"
                  "    if (marker != 0) __atomic_store_n((unsigned char*)marker, 0xa5, __ATOMIC_RELEASE);\n"
                  "    p = (volatile unsigned char*)(cur + (uintptr_t)offset);\n"
                  "    if (write_flag) { *p = 0x5a; return *p == 0x5a ? 0 : -2; }\n"
                  "    (void)*p;\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_brk_grow_probe(int64_t grow) {\n"
                  "    void *old, *grown;\n"
                  "    volatile unsigned char *p;\n"
                  "    uint64_t off;\n"
                  "    if (grow <= 0) return -1;\n"
                  "    old = sbrk(0); if (old == (void*)-1) return -2;\n"
                  "    grown = sbrk((intptr_t)grow);\n"
                  "    if (grown == (void*)-1) return -(errno ? errno : 3);\n"
                  "    for (off = 0; off < (uint64_t)grow; off += 4096u) {\n"
                  "        p = (volatile unsigned char*)((uintptr_t)old + (uintptr_t)off);\n"
                  "        *p = (unsigned char)(0x40u + off / 4096u);\n"
                  "        if (*p != (unsigned char)(0x40u + off / 4096u)) return -4;\n"
                  "    }\n"
                  "    p = (volatile unsigned char*)((uintptr_t)old + (uintptr_t)grow - 1);\n"
                  "    *p = 0x5a; if (*p != 0x5a) return -4;\n"
                  "    if (sbrk(-(intptr_t)grow) == (void*)-1) return -5;\n"
                  "    return 0;\n"
                  "}\n"
                  "EXPORT int mem_brk_grow_shrink_access(int64_t grow, int write_flag, uintptr_t marker) {\n"
                  "    void *old, *grown;\n"
                  "    volatile unsigned char *p;\n"
                  "    if (grow <= 0) return -1;\n"
                  "    old = sbrk(0); if (old == (void*)-1) return -2;\n"
                  "    grown = sbrk((intptr_t)grow);\n"
                  "    if (grown == (void*)-1) return -(errno ? errno : 3);\n"
                  "    p = (volatile unsigned char*)((uintptr_t)old + (uintptr_t)grow - 1);\n"
                  "    *p = 0x5a; if (*p != 0x5a) return -4;\n"
                  "    if (sbrk(-(intptr_t)grow) == (void*)-1) return -5;\n"
                  "    if (marker != 0) __atomic_store_n((unsigned char*)marker, 0xa5, __ATOMIC_RELEASE);\n"
                  "    p = (volatile unsigned char*)old;\n"
                  "    if (write_flag) { *p = 0x6b; return *p == 0x6b ? 0 : -6; }\n"
                  "    (void)*p;\n"
                  "    return 0;\n"
                  "}\n", f);
            fclose(f);
        }
        snprintf(cmd, sizeof(cmd),
                 "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' '%s' 2>/dev/null",
                 guest_so, guest_src);
        if (system(cmd) != 0) {
            fprintf(stderr, "FAIL runtime.memory: zig cc failed for memory integration fixture\n");
            g_fail++;
            executable = 0;
        }
        }
        if (executable) {
            args.guest = guest_so;
            args.log_path = log_path;
            CHECK(run_child(child_map_fixed_host, &args, 0) == 1);
            CHECK(run_child(child_file_fixed, &args, 0) == 1);
            CHECK(run_child(child_guest_alloc_and_premap, &args, 0) == 1);
            CHECK(run_child(child_madvise_host, &args, 0) == 1);
            CHECK(run_child(child_madvise_host_shared, &args, 0) == 1);
            CHECK(run_child(child_posix_madvise_non_dontneed, &args, 0) == 1);
            CHECK(run_child(child_madvise_guest_edges, &args, 0) == 1);
            test_madvise_4k_branch(guest_so, log_path);
            CHECK(run_child(child_brk_grow_legal, &args, 0) == 1);
            CHECK(run_child(child_brk_fixed_remap, &args, 0) == 1);
            {
                struct brk_probe_arg ba = {0};
                int ok;
                ba.guest = guest_so;
                ba.log_path = log_path;
                ba.mode = 0;
                ba.write_flag = 0;
                ba.offset = 4096;
                ok = run_child_fault(child_brk_probe, &ba);
                if (!ok) {
                    fprintf(stderr,
                            "FAIL runtime.memory: guest read outside current "
                            "brk did not fault\n");
                }
                CHECK(ok == 1);
                ba.mode = 0;
                ba.write_flag = 1;
                ba.offset = 4096;
                ok = run_child_fault(child_brk_probe, &ba);
                if (!ok) {
                    fprintf(stderr,
                            "FAIL runtime.memory: guest write outside current "
                            "brk did not fault\n");
                }
                CHECK(ok == 1);
                ba.mode = 0;
                ba.write_flag = 0;
                ba.offset = ((uint64_t)1 << 30) - 4096;
                ok = run_child_fault(child_brk_probe, &ba);
                if (!ok) {
                    fprintf(stderr,
                            "FAIL runtime.memory: guest read near 1GiB arena "
                            "end did not fault\n");
                }
                CHECK(ok == 1);
                ba.mode = 1;
                ba.write_flag = 1;
                ba.grow = 4096;
                ok = run_child_fault(child_brk_probe, &ba);
                if (!ok) {
                    fprintf(stderr,
                            "FAIL runtime.memory: guest access to old brk after "
                            "shrink did not fault\n");
                }
                CHECK(ok == 1);
            }
            unlink(log_path);
            CHECK(run_child(child_illegal_access, &args, SIGSEGV) == 1);
            {
                FILE *f = fopen(log_path, "rb");
                char log[4096];
                size_t n = f ? fread(log, 1, sizeof(log) - 1, f) : 0;
                if (f)
                    fclose(f);
                log[n] = '\0';
                CHECK(n > 0);
                CHECK(strstr(log, "guest_pc=") != NULL);
                CHECK(strstr(log, "guest_mem.so") != NULL);
                CHECK(strstr(log, "mem_access_illegal") != NULL ||
                      strstr(log, "offset=0x") != NULL);
            }
        }
        cleanup_mem_tmpdir();
    }

    printf("runtime memory tests: %d passed, %d failed, %d skipped\n", g_pass,
           g_fail, g_skipped);
    if (g_fail != 0)
        return 1;
    return g_skipped > 0 ? WEFT_TEST_SKIP_RETURN_CODE : 0;
}
