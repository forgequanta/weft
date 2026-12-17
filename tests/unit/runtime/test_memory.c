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
#include <dlfcn.h>
#include <errno.h>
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

    snprintf(path, sizeof(path), "/tmp/weft-mem-int-XXXXXX");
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
        char tmp_template[] = "/tmp/weft-mem-unit.XXXXXX";
        char *tmpdir = mkdtemp(tmp_template);
        char guest_src[512], guest_so[512], log_path[512];
        char cmd[2048];
        struct integ_args args;
        int executable = 1;

        if (!tmpdir) {
            fprintf(stderr, "FAIL: mkdtemp: %s\n", strerror(errno));
            return 1;
        }
        snprintf(guest_src, sizeof(guest_src), "%s/guest_mem.c", tmpdir);
        snprintf(guest_so, sizeof(guest_so), "%s/guest_mem.so", tmpdir);
        snprintf(log_path, sizeof(log_path), "%s/crash.log", tmpdir);
        {
            FILE *f = fopen(guest_src, "w");
            if (!f) {
                fprintf(stderr, "FAIL: cannot create guest source\n");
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
                  "}\n", f);
            fclose(f);
        }
        snprintf(cmd, sizeof(cmd),
                 "zig cc -target x86_64-linux-gnu -shared -fPIC -O2 -o '%s' '%s' 2>/dev/null",
                 guest_so, guest_src);
        if (system(cmd) != 0) {
            fprintf(stderr, "SKIP: zig cc unavailable for memory integration tests\n");
            executable = 0;
        }
        if (executable) {
            args.guest = guest_so;
            args.log_path = log_path;
            CHECK(run_child(child_map_fixed_host, &args, 0) == 1);
            CHECK(run_child(child_file_fixed, &args, 0) == 1);
            CHECK(run_child(child_guest_alloc_and_premap, &args, 0) == 1);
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
        {
            char rm_cmd[1024];
            snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", tmpdir);
            (void)system(rm_cmd);
        }
    }

    printf("runtime memory tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
