/* Unit tests for signature-aware method stubs and signature cache (task 3.7). */
#define _GNU_SOURCE 1
#include <dlfcn.h>
#include <errno.h>
#include <ffi.h>
#include <math.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

#include "weft.h"
#include "weft_engine.h"
#include "api/signature_api.h"
#include "abi/classify.h"
#include "abi/weft_abi.h"
#include "loader/dl_api.h"
#include "runtime/weft_runtime.h"
#include "../../fixtures/mock_engine/mock_engine_test_helpers.h"

static int g_pass = 0;
static int g_fail = 0;
static int g_skip = 0;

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

#define SKIP(reason)                                                       \
    do {                                                                   \
        g_skip++;                                                          \
        printf("[SKIP] %s\n", reason);                                     \
    } while (0)

/* ---- helpers ---- */

/* Task 4.5 red probe: signature_api currently allocates/zeros a 64KiB pseudo
 * guest stack per host->guest call via posix_memalign. Interpose it only while
 * tracking so assertions stay stable without requiring linker --wrap flags. */
static int (*g_real_posix_memalign)(void **, size_t, size_t);
static int g_posix_memalign_track;
static int g_posix_memalign_big_calls;
static size_t g_posix_memalign_big_size;

int posix_memalign(void **memptr, size_t alignment, size_t size)
{
    if (g_real_posix_memalign == NULL) {
        g_real_posix_memalign =
            (int (*)(void **, size_t, size_t))dlsym(RTLD_NEXT,
                                                    "posix_memalign");
        if (g_real_posix_memalign == NULL)
            return ENOMEM;
    }
    if (g_posix_memalign_track && size >= 64u * 1024u) {
        g_posix_memalign_big_calls++;
        g_posix_memalign_big_size = size;
    }
    return g_real_posix_memalign(memptr, alignment, size);
}

/* Task 4.11: gate/interpose libffi closure allocation so signature-closure
 * creation races (loser publication, set_ops/clear_ops invalidation) are
 * deterministic, and count alloc/free to verify unpublished closure cleanup. */
static void *(*g_real_ffi_closure_alloc)(size_t, void **);
static void (*g_real_ffi_closure_free)(void *);
static pthread_once_t g_ffi_closure_once = PTHREAD_ONCE_INIT;
static _Atomic int g_closure_barrier_on;
static pthread_barrier_t g_closure_barrier;
static pthread_mutex_t g_closure_gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_closure_gate_cv = PTHREAD_COND_INITIALIZER;
static int g_closure_gate_block_on;
static int g_closure_gate_entered;
static int g_closure_gate_release;
static int g_closure_track;
static _Atomic int g_closure_alloc_calls;
static _Atomic int g_closure_free_calls;

static void resolve_real_ffi_closure(void)
{
    g_real_ffi_closure_alloc =
        (void *(*)(size_t, void **))dlsym(RTLD_NEXT, "ffi_closure_alloc");
    g_real_ffi_closure_free =
        (void (*)(void *))dlsym(RTLD_NEXT, "ffi_closure_free");
}

void *ffi_closure_alloc(size_t size, void **code)
{
    pthread_once(&g_ffi_closure_once, resolve_real_ffi_closure);
    if (g_closure_track)
        atomic_fetch_add_explicit(&g_closure_alloc_calls, 1,
                                  memory_order_relaxed);
    if (atomic_load_explicit(&g_closure_barrier_on, memory_order_acquire))
        pthread_barrier_wait(&g_closure_barrier);
    pthread_mutex_lock(&g_closure_gate_mu);
    if (g_closure_gate_block_on) {
        g_closure_gate_entered = 1;
        pthread_cond_broadcast(&g_closure_gate_cv);
        while (!g_closure_gate_release)
            pthread_cond_wait(&g_closure_gate_cv, &g_closure_gate_mu);
        g_closure_gate_release = 0;
        g_closure_gate_block_on = 0;
    }
    pthread_mutex_unlock(&g_closure_gate_mu);
    if (g_real_ffi_closure_alloc == NULL) {
        if (code != NULL)
            *code = NULL;
        return NULL;
    }
    return g_real_ffi_closure_alloc(size, code);
}

void ffi_closure_free(void *ptr)
{
    pthread_once(&g_ffi_closure_once, resolve_real_ffi_closure);
    if (g_closure_track)
        atomic_fetch_add_explicit(&g_closure_free_calls, 1,
                                  memory_order_relaxed);
    if (g_real_ffi_closure_free != NULL)
        g_real_ffi_closure_free(ptr);
}

static uint32_t f32_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

static uint64_t f64_bits(double d)
{
    uint64_t u;
    memcpy(&u, &d, 8);
    return u;
}

static uint64_t read_le64(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

/* Task 2.4 D1: signature API only accepts a live singleton context. */
static weft_ctx *g_method_live_ctx;
static weft_ctx *new_ctx(void)
{
    if (g_method_live_ctx == NULL) {
        g_method_live_ctx = weft_load(NULL);
        if (g_method_live_ctx == NULL) {
            fprintf(stderr,
                    "method_stub: weft_load(NULL) failed: %s\n",
                    weft_dlapi_error_peek(NULL)
                        ? weft_dlapi_error_peek(NULL)
                        : "(no error)");
        }
    }
    return g_method_live_ctx;
}

/* ---- mock engine ops ---- */

typedef struct mock_sym {
    void *handle;
    const char *name;
    void *entry;
} mock_sym;

typedef struct mock_engine {
    pthread_mutex_t lock;
    int calls;
    int dlsym_calls;
    void *last_entry;
    weft_guest_regs last_regs;
    unsigned char last_stack[256];
    uint64_t last_retaddr;
    unsigned char last_x87[16];
    int side_hits;
    int (*handler)(struct mock_engine *m, void *entry,
                   weft_guest_regs *regs, unsigned char x87_ret[16]);
    mock_sym syms[16];
    size_t sym_count;
} mock_engine;

static int mock_engine_call(weft_ctx *w, void *entry, weft_guest_regs *regs,
                            unsigned char x87_ret[16], void *user)
{
    mock_engine *m = (mock_engine *)user;
    int rc;

    (void)w;
    pthread_mutex_lock(&m->lock);
    m->calls++;
    m->last_entry = entry;
    m->last_regs = *regs;
    if (regs->rsp != 0) {
        m->last_retaddr = *(const uint64_t *)(uintptr_t)regs->rsp;
        memcpy(m->last_stack, (const void *)(uintptr_t)(regs->rsp + 8),
               sizeof(m->last_stack));
    }
    pthread_mutex_unlock(&m->lock);

    if (m->handler != NULL)
        rc = m->handler(m, entry, regs, x87_ret);
    else
        rc = WEFT_OK;

    pthread_mutex_lock(&m->lock);
    m->last_regs = *regs;
    memcpy(m->last_x87, x87_ret, 16);
    pthread_mutex_unlock(&m->lock);
    return rc;
}

static int mock_dlsym(weft_ctx *w, void *handle, const char *name,
                      void **out_entry, void *user)
{
    mock_engine *m = (mock_engine *)user;
    size_t i;
    (void)w;

    pthread_mutex_lock(&m->lock);
    m->dlsym_calls++;
    for (i = 0; i < m->sym_count; i++) {
        if (m->syms[i].handle == handle &&
            strcmp(m->syms[i].name, name) == 0) {
            *out_entry = m->syms[i].entry;
            pthread_mutex_unlock(&m->lock);
            return WEFT_OK;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return WEFT_ERR_NOT_FOUND;
}

static void mock_init(mock_engine *m)
{
    memset(m, 0, sizeof(*m));
    pthread_mutex_init(&m->lock, NULL);
}

static void mock_add_sym(mock_engine *m, void *handle, const char *name,
                         void *entry)
{
    if (m->sym_count < sizeof(m->syms) / sizeof(m->syms[0])) {
        m->syms[m->sym_count].handle = handle;
        m->syms[m->sym_count].name = name;
        m->syms[m->sym_count].entry = entry;
        m->sym_count++;
    }
}

static int set_mock_ops(weft_ctx *ctx, mock_engine *m)
{
    weft_api_signature_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.engine_call = mock_engine_call;
    ops.dlsym = mock_dlsym;
    ops.user = m;
    return weft_api_signature_set_ops(ctx, &ops);
}

/* ---- mock handlers ---- */

static int h_add2(mock_engine *m, void *entry, weft_guest_regs *regs,
                  unsigned char x87_ret[16])
{
    (void)m;
    (void)entry;
    (void)x87_ret;
    regs->rax = (uint64_t)(int64_t)((int32_t)regs->rdi + (int32_t)regs->rsi);
    return WEFT_OK;
}

static int h_entry_sum(mock_engine *m, void *entry, weft_guest_regs *regs,
                       unsigned char x87_ret[16])
{
    int32_t sum = (int32_t)regs->rdi + (int32_t)regs->rsi;
    (void)m;
    (void)x87_ret;
    if (entry == (void *)0x7003)
        sum += (int32_t)regs->rdx;
    regs->rax = (uint64_t)(int64_t)sum;
    return WEFT_OK;
}

static int h_void_hit(mock_engine *m, void *entry, weft_guest_regs *regs,
                      unsigned char x87_ret[16])
{
    (void)entry;
    (void)regs;
    (void)x87_ret;
    m->side_hits++;
    return WEFT_OK;
}

static int h_double_add(mock_engine *m, void *entry, weft_guest_regs *regs,
                        unsigned char x87_ret[16])
{
    double a, b, r;
    uint64_t ua = regs->xmm[0][0];
    uint64_t ub = regs->xmm[1][0];
    (void)m;
    (void)entry;
    (void)x87_ret;
    memcpy(&a, &ua, 8);
    memcpy(&b, &ub, 8);
    r = a + b;
    regs->xmm[0][0] = f64_bits(r);
    regs->rax = 0xDEADBEEF; /* return junk to prove result from xmm0 */
    return WEFT_OK;
}

static int h_float_add(mock_engine *m, void *entry, weft_guest_regs *regs,
                       unsigned char x87_ret[16])
{
    float a, b, r;
    uint32_t ua = (uint32_t)regs->xmm[0][0];
    uint32_t ub = (uint32_t)regs->xmm[1][0];
    (void)m;
    (void)entry;
    (void)x87_ret;
    memcpy(&a, &ua, 4);
    memcpy(&b, &ub, 4);
    r = a + b;
    regs->xmm[0][0] = f32_bits(r);
    return WEFT_OK;
}

static int h_ptr_echo(mock_engine *m, void *entry, weft_guest_regs *regs,
                      unsigned char x87_ret[16])
{
    (void)m;
    (void)entry;
    (void)x87_ret;
    regs->rax = regs->rdi + 0x20;
    return WEFT_OK;
}

static int h_ret_hello(mock_engine *m, void *entry, weft_guest_regs *regs,
                       unsigned char x87_ret[16])
{
    static const char hello[] = "hello-guest-stub";
    (void)m;
    (void)entry;
    (void)x87_ret;
    regs->rax = (uint64_t)(uintptr_t)hello;
    return WEFT_OK;
}

static int h_ret_u8(mock_engine *m, void *entry, weft_guest_regs *regs,
                    unsigned char x87_ret[16])
{
    (void)m;
    (void)entry;
    (void)x87_ret;
    regs->rax = 0xDEADBEEF000000ABULL;
    return WEFT_OK;
}

static int h_sum8i(mock_engine *m, void *entry, weft_guest_regs *regs,
                   unsigned char x87_ret[16])
{
    const unsigned char *st =
        (const unsigned char *)(uintptr_t)(regs->rsp + 8);
    uint64_t sum = regs->rdi + regs->rsi + regs->rdx + regs->rcx +
                   regs->r8 + regs->r9;
    (void)m;
    (void)entry;
    (void)x87_ret;
    sum += read_le64(st + 0);
    sum += read_le64(st + 8);
    regs->rax = sum;
    return WEFT_OK;
}

static int h_sum10d(mock_engine *m, void *entry, weft_guest_regs *regs,
                    unsigned char x87_ret[16])
{
    const unsigned char *st =
        (const unsigned char *)(uintptr_t)(regs->rsp + 8);
    double sum = 0.0;
    int i;
    (void)m;
    (void)entry;
    (void)x87_ret;
    for (i = 0; i < 8; i++) {
        double d;
        uint64_t u = regs->xmm[i][0];
        memcpy(&d, &u, 8);
        sum += d;
    }
    {
        double d9, d10;
        uint64_t u9 = read_le64(st + 0);
        uint64_t u10 = read_le64(st + 8);
        memcpy(&d9, &u9, 8);
        memcpy(&d10, &u10, 8);
        sum += d9 + d10;
    }
    regs->xmm[0][0] = f64_bits(sum);
    return WEFT_OK;
}

struct S8 { int a, b; };
struct S12 { int a, b, c; };
struct S16 { double a, b; };
struct S16ID { int i; double d; };
struct S24 { int64_t a, b, c; };

static int h_s8(mock_engine *m, void *entry, weft_guest_regs *regs,
                unsigned char x87_ret[16])
{
    uint64_t in = regs->rdi;
    int32_t a = (int32_t)(in & 0xFFFFFFFFu);
    int32_t b = (int32_t)(in >> 32);
    uint64_t out = ((uint64_t)(uint32_t)(b + 2) << 32) |
                   (uint32_t)(a + 1);
    (void)m;
    (void)entry;
    (void)x87_ret;
    regs->rax = out;
    return WEFT_OK;
}

static int h_s12(mock_engine *m, void *entry, weft_guest_regs *regs,
                 unsigned char x87_ret[16])
{
    uint64_t in0 = regs->rdi;
    uint64_t in1 = regs->rsi;
    int32_t a = (int32_t)(in0 & 0xFFFFFFFFu);
    int32_t b = (int32_t)(in0 >> 32);
    int32_t c = (int32_t)in1;
    (void)m;
    (void)entry;
    (void)x87_ret;
    regs->rax = ((uint64_t)(uint32_t)(b + 2) << 32) |
                (uint32_t)(a + 1);
    regs->rdx = (uint64_t)(uint32_t)(c + 3);
    return WEFT_OK;
}

static int h_s16(mock_engine *m, void *entry, weft_guest_regs *regs,
                 unsigned char x87_ret[16])
{
    double a, b;
    uint64_t ua = regs->xmm[0][0], ub = regs->xmm[1][0];
    (void)m;
    (void)entry;
    (void)x87_ret;
    memcpy(&a, &ua, 8);
    memcpy(&b, &ub, 8);
    regs->xmm[0][0] = f64_bits(a + 1.5);
    regs->xmm[1][0] = f64_bits(b + 2.5);
    return WEFT_OK;
}

static int h_s16id(mock_engine *m, void *entry, weft_guest_regs *regs,
                   unsigned char x87_ret[16])
{
    double d;
    uint64_t ud = regs->xmm[0][0];
    int32_t i = (int32_t)regs->rdi;
    (void)m;
    (void)entry;
    (void)x87_ret;
    memcpy(&d, &ud, 8);
    regs->rax = (uint64_t)(uint32_t)(i + 7);
    regs->xmm[0][0] = f64_bits(d + 1.25);
    return WEFT_OK;
}

static int h_s24(mock_engine *m, void *entry, weft_guest_regs *regs,
                 unsigned char x87_ret[16])
{
    const unsigned char *st =
        (const unsigned char *)(uintptr_t)(regs->rsp + 8);
    struct S24 in, out;
    void *sret = (void *)(uintptr_t)regs->rdi;
    (void)m;
    (void)entry;
    (void)x87_ret;
    memcpy(&in, st, sizeof(in));
    out.a = in.a + 1;
    out.b = in.b + 2;
    out.c = in.c + 3;
    memcpy(sret, &out, sizeof(out));
    return WEFT_OK;
}

static int h_ld_add(mock_engine *m, void *entry, weft_guest_regs *regs,
                    unsigned char x87_ret[16])
{
    const unsigned char *st =
        (const unsigned char *)(uintptr_t)(regs->rsp + 8);
    unsigned char b1[16], b2[16], br[16];
    long double a, b, r;
    (void)m;
    (void)entry;
    if (weft_long_double_x87_to_binary128(st, b1, NULL, 0) != WEFT_OK)
        return WEFT_ERR_INVALID;
    if (weft_long_double_x87_to_binary128(st + 16, b2, NULL, 0) != WEFT_OK)
        return WEFT_ERR_INVALID;
    memcpy(&a, b1, sizeof(a));
    memcpy(&b, b2, sizeof(b));
    r = a + b;
    memcpy(br, &r, sizeof(br));
    if (weft_long_double_binary128_to_x87(br, x87_ret, NULL, 0) != WEFT_OK)
        return WEFT_ERR_INVALID;
    return WEFT_OK;
}

/* Task 4.7 red contract: engine call returns D through regs->x87_ret directly;
 * stub must not build/execute a host-heap x86 thunk, rewrite the entry pointer
 * or rely on r15. */
static int h_ld_add_via_regs(mock_engine *m, void *entry,
                             weft_guest_regs *regs,
                             unsigned char x87_ret[16])
{
    const unsigned char *st =
        (const unsigned char *)(uintptr_t)(regs->rsp + 8);
    unsigned char b1[16], b2[16], br[16];
    long double a, b, r;
    (void)m;
    (void)entry;
    (void)x87_ret; /* must be written through regs->x87_ret only */
    if (regs->x87_ret == NULL)
        return WEFT_ERR_INVALID;
    if (weft_long_double_x87_to_binary128(st, b1, NULL, 0) != WEFT_OK)
        return WEFT_ERR_INVALID;
    if (weft_long_double_x87_to_binary128(st + 16, b2, NULL, 0) != WEFT_OK)
        return WEFT_ERR_INVALID;
    memcpy(&a, b1, sizeof(a));
    memcpy(&b, b2, sizeof(b));
    r = a + b;
    memcpy(br, &r, sizeof(br));
    if (weft_long_double_binary128_to_x87(br, regs->x87_ret, NULL, 0) !=
        WEFT_OK)
        return WEFT_ERR_INVALID;
    return WEFT_OK;
}

/* ---- test 1: method stub registers, stack and types ---- */

static void test_method_stub_calls(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    void *stub;
    char err[256];

    mock_init(&m);
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);

    /* int add(int, int) */
    m.handler = h_add2;
    stub = weft_method_stub(ctx, "iFii", (const void *)0x1111);
    CHECK(stub != NULL);
    {
        int (*fn)(int, int) = (int (*)(int, int))stub;
        CHECK(fn(3, 4) == 7);
        CHECK(fn(-10, 3) == -7);
    }
    CHECK(m.calls == 2);
    CHECK(m.last_entry == (void *)0x1111);
    CHECK(m.last_regs.rdi == (uint64_t)(uint32_t)(int32_t)-10);
    CHECK(m.last_regs.rsi == 3);
    CHECK((m.last_regs.rsp % 16) == 8);
    CHECK(m.last_retaddr == 0);
    CHECK(weft_method_stub(ctx, "iFii", (const void *)0x1111) == stub);

    /* void return */
    m.handler = h_void_hit;
    m.side_hits = 0;
    stub = weft_method_stub(ctx, "vFv", (const void *)0x2222);
    CHECK(stub != NULL);
    {
        void (*fn)(void) = (void (*)(void))stub;
        fn();
        CHECK(m.side_hits == 1);
    }

    /* uint8_t return normalized */
    m.handler = h_ret_u8;
    stub = weft_method_stub(ctx, "BFv", (const void *)0x2223);
    CHECK(stub != NULL);
    {
        uint8_t (*fn)(void) = (uint8_t (*)(void))stub;
        CHECK(fn() == 0xAB);
    }

    /* double args/return via xmm0/xmm1 */
    m.handler = h_double_add;
    stub = weft_method_stub(ctx, "dFdd", (const void *)0x3333);
    CHECK(stub != NULL);
    {
        double (*fn)(double, double) =
            (double (*)(double, double))stub;
        CHECK(fn(1.5, 2.25) == 3.75);
    }
    CHECK(m.last_regs.xmm[0][0] == f64_bits(3.75));

    /* float args/return */
    m.handler = h_float_add;
    stub = weft_method_stub(ctx, "fFff", (const void *)0x3444);
    CHECK(stub != NULL);
    {
        float (*fn)(float, float) = (float (*)(float, float))stub;
        CHECK(fn(1.5f, 2.25f) == 3.75f);
    }

    /* pointer arg/return */
    m.handler = h_ptr_echo;
    stub = weft_method_stub(ctx, "pFp", (const void *)0x3555);
    CHECK(stub != NULL);
    {
        void *(*fn)(void *) = (void *(*)(void *))stub;
        CHECK(fn((void *)0x1000) == (void *)0x1020);
    }

    /* 8 int args: 6 registers + 2 stack slots */
    m.handler = h_sum8i;
    stub = weft_method_stub(ctx, "iFiiiiiiii", (const void *)0x4000);
    CHECK(stub != NULL);
    {
        int (*fn)(int, int, int, int, int, int, int, int) =
            (int (*)(int, int, int, int, int, int, int, int))stub;
        CHECK(fn(1, 2, 3, 4, 5, 6, 7, 8) == 36);
    }
    CHECK(m.last_regs.rdi == 1);
    CHECK(m.last_regs.rsi == 2);
    CHECK(m.last_regs.rdx == 3);
    CHECK(m.last_regs.rcx == 4);
    CHECK(m.last_regs.r8 == 5);
    CHECK(m.last_regs.r9 == 6);
    CHECK(read_le64(m.last_stack + 0) == 7);
    CHECK(read_le64(m.last_stack + 8) == 8);
    CHECK((m.last_regs.rsp % 16) == 8);

    /* 10 double args: 8 xmm + 2 stack slots */
    m.handler = h_sum10d;
    stub = weft_method_stub(ctx, "dFdddddddddd", (const void *)0x4001);
    CHECK(stub != NULL);
    {
        double (*fn)(double, double, double, double, double, double,
                     double, double, double, double) =
            (double (*)(double, double, double, double, double, double,
                        double, double, double, double))stub;
        CHECK(fn(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) == 55.0);
    }
    CHECK(read_le64(m.last_stack + 0) == f64_bits(9.0));
    CHECK(read_le64(m.last_stack + 8) == f64_bits(10.0));

    /* 8-byte struct arg and return */
    m.handler = h_s8;
    stub = weft_method_stub(ctx, "H{ii}FH{ii}", (const void *)0x5000);
    CHECK(stub != NULL);
    {
        struct S8 (*fn)(struct S8) = (struct S8 (*)(struct S8))stub;
        struct S8 in = { 10, 20 };
        struct S8 out = fn(in);
        CHECK(out.a == 11 && out.b == 22);
    }

    /* 12-byte struct: two integer registers each direction */
    m.handler = h_s12;
    stub = weft_method_stub(ctx, "H{iii}FH{iii}", (const void *)0x5001);
    CHECK(stub != NULL);
    {
        struct S12 (*fn)(struct S12) = (struct S12 (*)(struct S12))stub;
        struct S12 in = { 1, 2, 3 };
        struct S12 out = fn(in);
        CHECK(out.a == 2 && out.b == 4 && out.c == 6);
    }

    /* 16-byte struct SSE classes */
    m.handler = h_s16;
    stub = weft_method_stub(ctx, "H{dd}FH{dd}", (const void *)0x5002);
    CHECK(stub != NULL);
    {
        struct S16 (*fn)(struct S16) = (struct S16 (*)(struct S16))stub;
        struct S16 in = { 1.0, 2.0 };
        struct S16 out = fn(in);
        CHECK(out.a == 2.5 && out.b == 4.5);
    }

    /* Mixed INTEGER+SSE struct: rdi int and xmm0 double */
    m.handler = h_s16id;
    stub = weft_method_stub(ctx, "H{id}FH{id}", (const void *)0x5003);
    CHECK(stub != NULL);
    {
        struct S16ID (*fn)(struct S16ID) =
            (struct S16ID (*)(struct S16ID))stub;
        struct S16ID in;
        struct S16ID out;
        memset(&in, 0, sizeof(in));
        memset(&out, 0, sizeof(out));
        in.i = 10;
        in.d = 2.5;
        out = fn(in);
        CHECK(out.i == 17 && out.d == 3.75);
    }

    /* >16B struct return uses hidden sret pointer in rdi + stack arg */
    m.handler = h_s24;
    stub = weft_method_stub(ctx, "H{lll}FH{lll}", (const void *)0x5004);
    CHECK(stub != NULL);
    {
        struct S24 (*fn)(struct S24) = (struct S24 (*)(struct S24))stub;
        struct S24 in = { 1, 2, 3 };
        struct S24 out = fn(in);
        CHECK(out.a == 2 && out.b == 4 && out.c == 6);
    }
    CHECK(m.last_regs.rdi != 0);
    CHECK(read_le64(m.last_stack + 0) == 1);
    CHECK(read_le64(m.last_stack + 8) == 2);
    CHECK(read_le64(m.last_stack + 16) == 3);

    /* long double D args on 16B-aligned stack and x87 return */
    m.handler = h_ld_add;
    stub = weft_method_stub(ctx, "DFDD", (const void *)0x6000);
    CHECK(stub != NULL);
    {
        long double (*fn)(long double, long double) =
            (long double (*)(long double, long double))stub;
        long double r = fn(1.5L, 2.25L);
        CHECK(r == 3.75L);
    }
    CHECK(m.last_regs.rdi == 0);
    CHECK(m.last_regs.rsi == 0);

    /* Error handling for method_stub arguments */
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(ctx, "iFqq", (const void *)0x1) == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(ctx, NULL, (const void *)0x1) == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(ctx, "iFii", NULL) == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(NULL, "iFii", (const void *)0x1) == NULL);
    CHECK(weft_dlapi_error_peek(NULL) != NULL);
    weft_dlapi_error_clear(NULL);

    /* Host->guest stubs must reject both static variadic 'V' and va_list 'A':
     * LoongArch va_list and x86_64 va_list layouts cannot be bridged by the
     * static libffi closure path. */
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(ctx, "iFiiV", (const void *)0x1) == NULL);
    {
        const char *e = weft_dlapi_error_peek(ctx);
        CHECK(e != NULL);
        CHECK(e != NULL &&
              (strstr(e, "variadic") != NULL || strstr(e, "V") != NULL ||
               strstr(e, "unsupported") != NULL));
    }
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(ctx, "iFiA", (const void *)0x1) == NULL);
    {
        const char *e = weft_dlapi_error_peek(ctx);
        CHECK(e != NULL);
        CHECK(e != NULL &&
              (strstr(e, "va_list") != NULL || strstr(e, "A") != NULL ||
               strstr(e, "unsupported") != NULL));
    }
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(ctx, "iFpA", (const void *)0x1) == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);

    weft_api_signature_ctx_destroy(ctx);
    weft_dlapi_error_clear(ctx);
    pthread_mutex_destroy(&m.lock);
    (void)err;
}

/* ---- test 2: dlsym_with_signature, cache keys and errors ---- */

typedef struct err_thread_arg {
    weft_ctx *ctx;
    int ok;
} err_thread_arg;

static void *err_thread_main(void *arg)
{
    err_thread_arg *a = (err_thread_arg *)arg;
    const char *before = weft_dlapi_error_peek(a->ctx);
    void *stub = weft_method_stub(a->ctx, "iFqq", (const void *)0x1);
    const char *after = weft_dlapi_error_peek(a->ctx);
    a->ok = (before == NULL && stub == NULL && after != NULL);
    return NULL;
}

static void test_dlsym_cache_errors(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m, m2;
    void *handle_a = (void *)0xA100;
    void *handle_b = (void *)0xB200;
    void *e_hello = (void *)0x1001;
    void *e_add2 = (void *)0x1002;
    void *e_add2b = (void *)0x1003;
    void *e_add3 = (void *)0x1004;
    void *stub, *stub_same, *stub_other, *stub_sig2;

    mock_init(&m);
    mock_add_sym(&m, handle_a, "hello", e_hello);
    mock_add_sym(&m, handle_a, "add2", e_add2);
    mock_add_sym(&m, handle_a, "add2b", e_add2b);
    mock_add_sym(&m, handle_b, "hello", e_add2b);
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);

    /* hello (pFv) through symbol resolution + stub */
    m.handler = h_ret_hello;
    stub = weft_dlsym_with_signature(ctx, handle_a, "hello", "pFv");
    CHECK(stub != NULL);
    {
        const char *(*fn)(void) = (const char *(*)(void))stub;
        CHECK(strcmp(fn(), "hello-guest-stub") == 0);
    }

    /* add(int,int) */
    m.handler = h_add2;
    stub = weft_dlsym_with_signature(ctx, handle_a, "add2", "iFii");
    CHECK(stub != NULL);
    {
        int (*fn)(int, int) = (int (*)(int, int))stub;
        CHECK(fn(3, 4) == 7);
    }
    CHECK(m.last_entry == e_add2);

    /* repeated query returns the same cached stub pointer */
    stub_same = weft_dlsym_with_signature(ctx, handle_a, "add2", "iFii");
    CHECK(stub_same == stub);

    /* same signature, different entry -> different stub and entry */
    stub_other = weft_dlsym_with_signature(ctx, handle_a, "add2b", "iFii");
    CHECK(stub_other != NULL && stub_other != stub);
    {
        int (*fn)(int, int) = (int (*)(int, int))stub_other;
        CHECK(fn(10, 20) == 30);
    }
    CHECK(m.last_entry == e_add2b);
    {
        int (*fn)(int, int) = (int (*)(int, int))stub;
        CHECK(fn(1, 2) == 3);
    }
    CHECK(m.last_entry == e_add2);

    /* same entry, different signature -> different stub pointers */
    m.handler = h_add2;
    stub_sig2 = weft_method_stub(ctx, "iFiii", e_add3);
    CHECK(stub_sig2 != NULL);
    {
        void *same_entry_i2 = weft_method_stub(ctx, "iFii", e_add3);
        int (*fn2)(int, int);
        int (*fn3)(int, int, int) = (int (*)(int, int, int))stub_sig2;
        CHECK(same_entry_i2 != NULL && same_entry_i2 != stub_sig2);
        fn2 = (int (*)(int, int))same_entry_i2;
        CHECK(fn3(1, 2, 3) == 3);
        CHECK(m.last_regs.rdx == 3);
        CHECK(fn2(4, 5) == 9);
        CHECK(m.last_regs.rdi == 4 && m.last_regs.rsi == 5);
    }

    /* symbols on different handles resolve independently */
    stub_same = weft_dlsym_with_signature(ctx, handle_b, "hello", "pFv");
    CHECK(stub_same != NULL && stub_same != stub);
    {
        const char *(*fn)(void) = (const char *(*)(void))stub_same;
        (void)fn();
    }
    CHECK(m.last_entry == e_add2b);

    /* invalid signature */
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(ctx, "iFqq", e_add2) == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);
    weft_dlapi_error_clear(ctx);
    CHECK(weft_dlsym_with_signature(ctx, handle_a, "add2", "iFqq") == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);

    /* host->guest A/V stubs are rejected through dlsym_with_signature too */
    weft_dlapi_error_clear(ctx);
    CHECK(weft_dlsym_with_signature(ctx, handle_a, "add2", "iFiA") == NULL);
    {
        const char *e = weft_dlapi_error_peek(ctx);
        CHECK(e != NULL);
        CHECK(e != NULL &&
              (strstr(e, "va_list") != NULL || strstr(e, "A") != NULL ||
               strstr(e, "unsupported") != NULL));
    }
    weft_dlapi_error_clear(ctx);
    CHECK(weft_dlsym_with_signature(ctx, handle_a, "add2", "iFiiV") == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);

    /* unknown symbol / invalid handle / empty name */
    weft_dlapi_error_clear(ctx);
    CHECK(weft_dlsym_with_signature(ctx, handle_a, "missing", "iFii") ==
          NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);
    weft_dlapi_error_clear(ctx);
    CHECK(weft_dlsym_with_signature(ctx, NULL, "add2", "iFii") == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);
    weft_dlapi_error_clear(ctx);
    CHECK(weft_dlsym_with_signature(ctx, handle_a, "", "iFii") == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);
    m.sym_count = 3; /* hide handle_b entry? no; unknown nonnull handle */
    weft_dlapi_error_clear(ctx);
    {
        void *bad_handle = (void *)0xDEAD;
        CHECK(weft_dlsym_with_signature(ctx, bad_handle, "add2", "iFii") ==
              NULL);
        CHECK(weft_dlapi_error_peek(ctx) != NULL);
    }
    m.sym_count = 4;

    /* TLS error isolation: another thread starts without this ctx's error */
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(ctx, "iFqq", e_add2) == NULL);
    {
        const char *main_err = weft_dlapi_error_peek(ctx);
        pthread_t th;
        err_thread_arg ta;
        CHECK(main_err != NULL);
        ta.ctx = ctx;
        ta.ok = 0;
        CHECK(pthread_create(&th, NULL, err_thread_main, &ta) == 0);
        pthread_join(th, NULL);
        CHECK(ta.ok == 1);
        CHECK(weft_dlapi_error_peek(ctx) != NULL);
        CHECK(weft_dlapi_error_peek(ctx) == main_err);
    }
    weft_dlapi_error_clear(ctx);

    /* Replacing ops on the singleton context releases old stubs and installs
     * a fresh cache for the new ops table; old pointers are invalid UB and
     * are not called. */
    m.handler = h_add2;
    {
        void *s1 = weft_method_stub(ctx, "iFii", e_add3);
        void *s2;
        int (*f2)(int, int);
        CHECK(s1 != NULL);
        mock_init(&m2);
        m2.handler = h_add2;
        CHECK(set_mock_ops(ctx, &m2) == WEFT_OK);
        s2 = weft_method_stub(ctx, "iFii", e_add3);
        f2 = (int (*)(int, int))s2;
        CHECK(s2 != NULL);
        CHECK(f2(10, 20) == 30);
    }

    weft_api_signature_ctx_destroy(ctx);
    weft_dlapi_error_clear(ctx);
    pthread_mutex_destroy(&m.lock);
    pthread_mutex_destroy(&m2.lock);
}

/* ---- test 3: concurrency ---- */

typedef struct conc_arg {
    weft_ctx *ctx;
    pthread_barrier_t *bar;
    void *entry;
    const char *sig;
    int arity;
    int iterations;
    void *stub;
    int ok;
} conc_arg;

static void *conc_thread(void *p)
{
    conc_arg *a = (conc_arg *)p;
    int i;
    a->ok = 1;
    pthread_barrier_wait(a->bar);
    for (i = 0; i < a->iterations; i++) {
        void *s = weft_method_stub(a->ctx, a->sig, a->entry);
        if (s == NULL) {
            a->ok = 0;
            break;
        }
        if (i == 0)
            a->stub = s;
        else if (s != a->stub) {
            a->ok = 0;
            break;
        }
        if (a->arity == 2) {
            int (*fn)(int, int) = (int (*)(int, int))s;
            if (fn(i, i * 2) != i * 3) {
                a->ok = 0;
                break;
            }
        } else {
            int (*fn)(int, int, int) = (int (*)(int, int, int))s;
            if (fn(i, i * 2, i * 3) != i * 6) {
                a->ok = 0;
                break;
            }
        }
    }
    return NULL;
}

static void test_concurrent_cache(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    void *entry2 = (void *)0x7002;
    void *entry3 = (void *)0x7003;
    pthread_t th[8];
    conc_arg args[8];
    pthread_barrier_t bar;
    int i;

    mock_init(&m);
    m.handler = h_entry_sum;
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    pthread_barrier_init(&bar, NULL, 8);

    /* 8 threads race on same (entry, signature) key. */
    for (i = 0; i < 8; i++) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].ctx = ctx;
        args[i].bar = &bar;
        args[i].entry = entry2;
        args[i].sig = "iFii";
        args[i].arity = 2;
        args[i].iterations = 60;
        CHECK(pthread_create(&th[i], NULL, conc_thread, &args[i]) == 0);
    }
    for (i = 0; i < 8; i++)
        pthread_join(th[i], NULL);
    for (i = 0; i < 8; i++) {
        CHECK(args[i].ok == 1);
        CHECK(args[i].stub == args[0].stub);
    }
    pthread_barrier_destroy(&bar);

    /* Concurrent first-resolution of different signatures/entries. */
    pthread_barrier_init(&bar, NULL, 8);
    for (i = 0; i < 8; i++) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].ctx = ctx;
        args[i].bar = &bar;
        args[i].entry = (i % 2 == 0) ? entry2 : entry3;
        args[i].sig = (i % 2 == 0) ? "iFii" : "iFiii";
        args[i].arity = (i % 2 == 0) ? 2 : 3;
        args[i].iterations = 40;
        CHECK(pthread_create(&th[i], NULL, conc_thread, &args[i]) == 0);
    }
    for (i = 0; i < 8; i++)
        pthread_join(th[i], NULL);
    for (i = 0; i < 8; i++)
        CHECK(args[i].ok == 1);
    for (i = 2; i < 8; i += 2)
        CHECK(args[i].stub == args[0].stub);
    for (i = 3; i < 8; i += 2)
        CHECK(args[i].stub == args[1].stub);
    CHECK(args[0].stub != args[1].stub);
    pthread_barrier_destroy(&bar);

    weft_api_signature_ctx_destroy(ctx);
    weft_dlapi_error_clear(ctx);
    pthread_mutex_destroy(&m.lock);
}

/* ---- test 4: lifecycle / invalidation / reload ---- */

static void test_lifecycle_invalidation(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    void *entry = (void *)0x8001;
    void *stub1, *stub2, *stub3;
    int (*fn)(int, int);

    mock_init(&m);
    m.handler = h_add2;
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    atomic_store_explicit(&g_closure_alloc_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_closure_free_calls, 0, memory_order_relaxed);
    g_closure_track = 1;

    stub1 = weft_method_stub(ctx, "iFii", entry);
    CHECK(stub1 != NULL);
    fn = (int (*)(int, int))stub1;
    CHECK(fn(3, 4) == 7);
    CHECK(m.calls == 1);

    m.handler = h_double_add;
    stub2 = weft_method_stub(ctx, "dFdd", entry);
    CHECK(stub2 != NULL);
    {
        double (*dfn)(double, double) =
            (double (*)(double, double))stub2;
        CHECK(dfn(1.5, 2.25) == 3.75);
    }
    CHECK(m.calls == 2);
    CHECK(atomic_load_explicit(&g_closure_alloc_calls,
                               memory_order_relaxed) == 2);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 0);

    /* Destroy context: frees both per-stub closures. Old pointers are invalid
     * UB after teardown and are not called. */
    weft_api_signature_ctx_destroy(ctx);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 2);
    CHECK(m.calls == 2);

    /* Reload (re-configure same ctx key): new stub works. */
    m.handler = h_add2;
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    stub3 = weft_method_stub(ctx, "iFii", entry);
    CHECK(stub3 != NULL);
    fn = (int (*)(int, int))stub3;
    CHECK(fn(20, 22) == 42);
    CHECK(m.calls == 3);
    CHECK(atomic_load_explicit(&g_closure_alloc_calls,
                               memory_order_relaxed) == 3);

    /* Clearing ops frees active stubs; creating a stub is rejected until ops
     * are installed again. */
    CHECK(weft_api_signature_clear_ops(ctx) == WEFT_OK);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 3);
    weft_dlapi_error_clear(ctx);
    CHECK(weft_method_stub(ctx, "iFii", entry) == NULL);
    CHECK(weft_dlapi_error_peek(ctx) != NULL);
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    stub1 = weft_method_stub(ctx, "iFii", entry);
    CHECK(stub1 != NULL);
    fn = (int (*)(int, int))stub1;
    CHECK(fn(5, 6) == 11);
    CHECK(m.calls == 4);
    CHECK(atomic_load_explicit(&g_closure_alloc_calls,
                               memory_order_relaxed) == 4);

    weft_api_signature_ctx_destroy(ctx);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 4);
    g_closure_track = 0;
    weft_dlapi_error_clear(ctx);
    pthread_mutex_destroy(&m.lock);
}

static int d1_error_mentions_invalid_ctx(const char *err)
{
    if (err == NULL || err[0] == '\0')
        return 0;
    return strstr(err, "context") != NULL ||
           strstr(err, "unloaded") != NULL ||
           strstr(err, "invalid") != NULL ||
           strstr(err, "not live") != NULL ||
           strstr(err, "stale") != NULL;
}

static void test_d1_fake_and_unloaded_ctx_rejected(void)
{
    enum { FAKE_STATE_COUNT = 1000 };
    weft_ctx *fake = (weft_ctx *)(uintptr_t)0x1000u;
    weft_ctx *live;
    const char *err;
    void *stub;
    size_t before;
    size_t after;
    size_t delta;
    int i;
    int bad_stub = 0;
    int bad_err = 0;

    /* Forged pointer must fail liveness before creating signature state/error
     * node, with a context-specific diagnostic (not "hook not configured"). */
    weft_dlapi_error_clear(fake);
    stub = weft_method_stub(fake, "iFv", (const void *)0x1234);
    CHECK(stub == NULL);
    err = weft_dlapi_error_peek(fake);
    if (!d1_error_mentions_invalid_ctx(err))
        fprintf(stderr,
                "method_stub D1 RED: forged ctx method_stub returned "
                "non-liveness diagnostic: %s\n",
                err ? err : "<null>");
    CHECK(d1_error_mentions_invalid_ctx(err));

    weft_dlapi_error_clear(fake);
    stub = weft_dlsym_with_signature(fake, (void *)0x2000, "fake_sym", "iFv");
    CHECK(stub == NULL);
    err = weft_dlapi_error_peek(fake);
    if (!d1_error_mentions_invalid_ctx(err))
        fprintf(stderr,
                "method_stub D1 RED: forged ctx dlsym_with_signature returned "
                "non-liveness diagnostic: %s\n",
                err ? err : "<null>");
    CHECK(d1_error_mentions_invalid_ctx(err));

    /* Repeated forged ctx calls must not create permanent signature states or
     * global dl_api error nodes. */
    before = mallinfo2().uordblks;
    for (i = 0; i < FAKE_STATE_COUNT; i++) {
        weft_ctx *f = (weft_ctx *)(uintptr_t)(0x100000u +
                                             (uintptr_t)i * 0x40u);
        void *s;
        weft_dlapi_error_clear(f);
        s = weft_method_stub(f, "iFv",
                             (const void *)(uintptr_t)(0x3000u + (uintptr_t)i));
        if (s != NULL)
            bad_stub++;
        err = weft_dlapi_error_peek(f);
        if (!d1_error_mentions_invalid_ctx(err))
            bad_err++;
    }
    after = mallinfo2().uordblks;
    delta = after >= before ? after - before : 0;
    if (bad_stub != 0 || bad_err != 0 || delta > 32u * 1024u) {
        fprintf(stderr,
                "method_stub D1 RED: %d forged ctx calls created permanent "
                "signature states/error nodes (bad_stub=%d bad_err=%d "
                "heap_delta=%zu)\n",
                FAKE_STATE_COUNT, bad_stub, bad_err, delta);
        g_fail++;
    }
    CHECK(bad_stub == 0);
    CHECK(bad_err == 0);
    CHECK(delta <= 32u * 1024u);

    /* Real unloaded context: after the last unload the old pointer must fail
     * liveness without creating new permanent state or reporting a hook
     * configuration error. */
    live = new_ctx();
    CHECK(live != NULL);
    if (live != NULL) {
        weft_api_signature_ctx_destroy(live);
        CHECK(weft_unload(live) == WEFT_OK);
        g_method_live_ctx = NULL;
        CHECK(weft_ctx_is_live(live) == 0);

        weft_dlapi_error_clear(live);
        stub = weft_method_stub(live, "iFv", (const void *)0x4321);
        CHECK(stub == NULL);
        err = weft_dlapi_error_peek(live);
        if (!d1_error_mentions_invalid_ctx(err))
            fprintf(stderr,
                    "method_stub D1 RED: unloaded ctx method_stub diagnostic "
                    "not liveness-related: %s\n",
                    err ? err : "<null>");
        CHECK(d1_error_mentions_invalid_ctx(err));

        weft_dlapi_error_clear(live);
        stub = weft_dlsym_with_signature(live, (void *)0x2000, "fake_sym",
                                         "iFv");
        CHECK(stub == NULL);
        err = weft_dlapi_error_peek(live);
        if (!d1_error_mentions_invalid_ctx(err))
            fprintf(stderr,
                    "method_stub D1 RED: unloaded ctx dlsym_with_signature "
                    "diagnostic not liveness-related: %s\n",
                    err ? err : "<null>");
        CHECK(d1_error_mentions_invalid_ctx(err));
    }
}

/* ---- task 3.2 red contracts: ops.user pin and retired stub reclaim ---- */

static uint64_t stub_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void stub_sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

typedef struct ops_pin_user {
    int magic;
    int pad[7];
} ops_pin_user;

#define OPS_PIN_MAGIC 0x5A17C0DE

static atomic_int g_pin_entered;
static atomic_int g_pin_freed;
static atomic_int g_pin_magic_ok;

static int ops_pin_dlsym(weft_ctx *w, void *handle, const char *name,
                         void **out_entry, void *user)
{
    ops_pin_user *u = (ops_pin_user *)user;
    uint64_t deadline;

    (void)w;
    (void)handle;
    (void)name;
    if (out_entry)
        *out_entry = NULL;
    atomic_store_explicit(&g_pin_entered, 1, memory_order_release);
    deadline = stub_mono_ms() + 200;
    while (!atomic_load_explicit(&g_pin_freed, memory_order_acquire) &&
           stub_mono_ms() < deadline)
        stub_sleep_ms(1);
    if (u != NULL && u->magic == OPS_PIN_MAGIC)
        atomic_store_explicit(&g_pin_magic_ok, 1, memory_order_release);
    return WEFT_ERR_NOT_FOUND;
}

typedef struct ops_clear_arg {
    weft_ctx *ctx;
    ops_pin_user *user;
} ops_clear_arg;

static void *ops_clear_thread(void *opaque)
{
    ops_clear_arg *a = (ops_clear_arg *)opaque;
    void *poison;
    size_t i;

    while (!atomic_load_explicit(&g_pin_entered, memory_order_acquire))
        stub_sleep_ms(1);
    /* Contract chosen for 3.4: clear_ops()/set_ops() quiesce already-copied
     * in-flight hook invocations before returning (or use an equivalent
     * explicit pin/release lifetime guarantee), so the caller may free
     * ops.user once clear_ops returns. The hook's bounded wait allows a
     * blocking quiesce implementation to complete without deadlock.
     * Old behavior returns immediately and frees ops.user under the hook. */
    (void)weft_api_signature_clear_ops(a->ctx);
    memset(a->user, 0, sizeof(*a->user));
    free(a->user);
    poison = malloc(sizeof(*a->user));
    if (poison != NULL)
        memset(poison, 0x41, sizeof(*a->user));
    /* Fill the size class as well so the stale read is deterministically
     * poisoned even in an ordinary (non-ASan) build. */
    for (i = 16; i <= 256; i += 16) {
        void *p = malloc(i);
        if (p != NULL)
            memset(p, 0x41, i);
    }
    (void)poison;
    atomic_store_explicit(&g_pin_freed, 1, memory_order_release);
    return NULL;
}

static void test_ops_user_pin_during_dlsym_hook(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    weft_api_signature_ops ops;
    ops_pin_user *u;
    ops_clear_arg ca;
    pthread_t clear_th;
    void *stub;

    CHECK(ctx != NULL);
    if (ctx == NULL)
        return;
    mock_init(&m);
    /* Ensure a clean active signature state for this ctx. */
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);

    u = (ops_pin_user *)calloc(1, sizeof(*u));
    CHECK(u != NULL);
    if (u == NULL)
        return;
    u->magic = OPS_PIN_MAGIC;
    memset(&ops, 0, sizeof(ops));
    ops.dlsym = ops_pin_dlsym;
    ops.user = u;
    CHECK(weft_api_signature_set_ops(ctx, &ops) == WEFT_OK);

    atomic_store(&g_pin_entered, 0);
    atomic_store(&g_pin_freed, 0);
    atomic_store(&g_pin_magic_ok, 0);
    ca.ctx = ctx;
    ca.user = u;
    CHECK(pthread_create(&clear_th, NULL, ops_clear_thread, &ca) == 0);
    stub = weft_dlsym_with_signature(ctx, (void *)(uintptr_t)0x1234,
                                     "pinned_sym", "iFii");
    (void)stub;
    pthread_join(clear_th, NULL);
    CHECK(atomic_load(&g_pin_magic_ok) == 1);
    if (atomic_load(&g_pin_magic_ok) != 1)
        fprintf(stderr,
                "RED 3.2 LIF-17: ops.user freed/changed while dlsym hook was "
                "in flight (no ops/user pin)\n");
    /* Restore mock ops for subsequent tests. */
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
}

static void test_retired_stubs_bounded_reclaim(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    size_t before, after, delta;
    int i;
    const int iterations = 1200;

    CHECK(ctx != NULL);
    if (ctx == NULL)
        return;
    mock_init(&m);
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);

    /* Warm up caches/allocator. */
    for (i = 0; i < 20; i++) {
        CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
        (void)weft_method_stub(ctx, "iFii",
                               (const void *)(uintptr_t)(0x2000 + (i & 7)));
    }
    before = mallinfo2().uordblks;
    for (i = 0; i < iterations; i++) {
        const char *sig = (i & 1) ? "DFD" : "iFii";
        CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
        (void)weft_method_stub(ctx, sig,
                               (const void *)(uintptr_t)(0x3000 + (i & 7)));
    }
    after = mallinfo2().uordblks;
    delta = after > before ? after - before : 0;
    if (delta >= 128u * 1024u)
        fprintf(stderr,
                "RED 3.2 LIF-10: %d invalidated stubs grew heap by %zu bytes "
                "(retired stubs never reclaimed)\n",
                iterations, delta);
    CHECK(delta < 128u * 1024u);
    weft_api_signature_ctx_destroy(ctx);
}

/* Normal per-stub closure ownership: each invalidate/recreate generation
 * frees the old closure and allocates a fresh one, and the final teardown
 * leaves no closures leaked. Old pointers are invalid UB; allocators may
 * reuse their closure storage for new stubs. */
static void test_stub_closure_reclaim_and_reload(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    void *stub;
    int i;

    CHECK(ctx != NULL);
    if (ctx == NULL)
        return;
    mock_init(&m);
    m.handler = h_add2;
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    atomic_store_explicit(&g_closure_alloc_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_closure_free_calls, 0, memory_order_relaxed);
    g_closure_track = 1;

    stub = weft_method_stub(ctx, "iFii", (const void *)0x9001);
    CHECK(stub != NULL);
    if (stub != NULL) {
        int (*fn)(int, int) = (int (*)(int, int))stub;
        CHECK(fn(3, 4) == 7);
    }

    for (i = 0; i < 96; i++) {
        void *fresh;
        int (*fn)(int, int);
        CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
        fresh = weft_method_stub(ctx, "iFii",
                                 (const void *)(uintptr_t)(0x9100 + i));
        CHECK(fresh != NULL);
        if (fresh == NULL)
            break;
        fn = (int (*)(int, int))fresh;
        CHECK(fn(10, 20) == 30);
        stub = fresh;
    }
    weft_api_signature_ctx_destroy(ctx);
    CHECK(atomic_load_explicit(&g_closure_alloc_calls,
                               memory_order_relaxed) == 97);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 97);

    /* Reload after full teardown yields a fresh working closure. */
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    stub = weft_method_stub(ctx, "iFii", (const void *)0x9001);
    CHECK(stub != NULL);
    if (stub != NULL) {
        int (*fn)(int, int) = (int (*)(int, int))stub;
        CHECK(fn(7, 8) == 15);
    }
    weft_api_signature_ctx_destroy(ctx);
    CHECK(atomic_load_explicit(&g_closure_alloc_calls,
                               memory_order_relaxed) == 98);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 98);
    g_closure_track = 0;
    weft_dlapi_error_clear(ctx);
    pthread_mutex_destroy(&m.lock);
}

/* Task 4.7 red contract: D-returning stubs must pass the original guest entry
 * to the engine and return the x87 result through regs->x87_ret, without a
 * host-heap x86 thunk or r14/r15 register convention. */
static void test_x87_return_no_heap_thunk(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    void *stub;
    const void *orig_entry = (const void *)0x6001;

    CHECK(ctx != NULL);
    if (ctx == NULL)
        return;
    mock_init(&m);
    m.handler = h_ld_add_via_regs;
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    stub = weft_method_stub(ctx, "DFDD", orig_entry);
    CHECK(stub != NULL);
    if (stub != NULL) {
        long double (*fn)(long double, long double) =
            (long double (*)(long double, long double))stub;
        long double r = fn(1.5L, 2.25L);
        CHECK(r == 3.75L);
        if (m.last_entry != orig_entry)
            fprintf(stderr,
                    "RED 4.7 thunk: D stub passed entry %p instead of original "
                    "guest entry %p (host-heap x87 thunk still in use)\n",
                    m.last_entry, orig_entry);
        CHECK(m.last_entry == orig_entry);
        if (m.last_regs.r15 != 0)
            fprintf(stderr,
                    "RED 4.7 thunk: D stub set r15=%llx to capture x87 result; "
                    "engine must write regs->x87_ret directly\n",
                    (unsigned long long)m.last_regs.r15);
        CHECK(m.last_regs.r15 == 0);
        CHECK(m.last_regs.x87_ret != NULL);
    }
    weft_api_signature_ctx_destroy(ctx);
    weft_dlapi_error_clear(ctx);
    pthread_mutex_destroy(&m.lock);
}

static void test_engine_stack_no_64k_heap_alloc(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    void *stub;

    if (ctx == NULL)
        return;
    mock_init(&m);
    m.handler = h_add2;
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    stub = weft_method_stub(ctx, "iFii", (const void *)0x9100);
    CHECK(stub != NULL);
    if (stub != NULL) {
        int (*fn)(int, int) = (int (*)(int, int))stub;
        g_posix_memalign_big_calls = 0;
        g_posix_memalign_big_size = 0;
        g_posix_memalign_track = 1;
        CHECK(fn(1, 2) == 3);
        CHECK(fn(4, 5) == 9);
        g_posix_memalign_track = 0;
        if (g_posix_memalign_big_calls != 0) {
            fprintf(stderr,
                    "RED 4.5: method_stub performed %d pseudo-stack "
                    "posix_memalign allocations >=64KiB (last size=%zu)\n",
                    g_posix_memalign_big_calls, g_posix_memalign_big_size);
        }
        CHECK(g_posix_memalign_big_calls == 0);
    }
    weft_api_signature_ctx_destroy(ctx);
    weft_dlapi_error_clear(ctx);
    pthread_mutex_destroy(&m.lock);
}

typedef struct closure_race_arg {
    weft_ctx *ctx;
    pthread_barrier_t *start;
    const char *sig;
    void *entry;
    void *stub;
} closure_race_arg;

static void *closure_race_worker(void *opaque)
{
    closure_race_arg *a = (closure_race_arg *)opaque;

    if (a->start != NULL)
        pthread_barrier_wait(a->start);
    a->stub = weft_method_stub(a->ctx, a->sig, a->entry);
    return NULL;
}

static void test_sig_closure_race_and_invalidation(void)
{
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    pthread_barrier_t start_bar;
    pthread_t th[2];
    closure_race_arg race[2];
    void *entry_a = (void *)0xa411;
    void *entry_b = (void *)0xa412;
    void *entry_c = (void *)0xa413;
    int i;

    if (ctx == NULL)
        return;
    mock_init(&m);
    m.handler = h_add2;
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);

    /* Two concurrent first-time creations for one key build two per-stub
     * closures; one publishes and the loser closure is destroyed. */
    pthread_barrier_init(&start_bar, NULL, 2);
    pthread_barrier_init(&g_closure_barrier, NULL, 2);
    atomic_store_explicit(&g_closure_barrier_on, 1, memory_order_release);
    atomic_store_explicit(&g_closure_alloc_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_closure_free_calls, 0, memory_order_relaxed);
    g_closure_track = 1;
    memset(race, 0, sizeof(race));
    for (i = 0; i < 2; i++) {
        race[i].ctx = ctx;
        race[i].start = &start_bar;
        race[i].sig = "iFiiii";
        race[i].entry = entry_a;
        CHECK(pthread_create(&th[i], NULL, closure_race_worker, &race[i]) ==
              0);
    }
    for (i = 0; i < 2; i++)
        pthread_join(th[i], NULL);
    g_closure_track = 0;
    atomic_store_explicit(&g_closure_barrier_on, 0, memory_order_release);
    pthread_barrier_destroy(&g_closure_barrier);
    pthread_barrier_destroy(&start_bar);
    CHECK(race[0].stub != NULL && race[0].stub == race[1].stub);
    CHECK(atomic_load_explicit(&g_closure_alloc_calls,
                               memory_order_relaxed) == 2);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 1);

    /* Release cached stubs from the first case with tracking off so later
     * closure free counts reflect only the publication-race closure. */
    CHECK(weft_api_signature_clear_ops(ctx) == WEFT_OK);
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);

    /* set_ops() during closure creation invalidates publication: the built
     * closure is destroyed and method_stub fails cleanly. */
    pthread_mutex_lock(&g_closure_gate_mu);
    g_closure_gate_block_on = 1;
    g_closure_gate_entered = 0;
    g_closure_gate_release = 0;
    pthread_mutex_unlock(&g_closure_gate_mu);
    atomic_store_explicit(&g_closure_alloc_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_closure_free_calls, 0, memory_order_relaxed);
    g_closure_track = 1;
    memset(&race[0], 0, sizeof(race[0]));
    race[0].ctx = ctx;
    race[0].sig = "iFiiiii";
    race[0].entry = entry_b;
    CHECK(pthread_create(&th[0], NULL, closure_race_worker, &race[0]) == 0);
    pthread_mutex_lock(&g_closure_gate_mu);
    while (!g_closure_gate_entered)
        pthread_cond_wait(&g_closure_gate_cv, &g_closure_gate_mu);
    pthread_mutex_unlock(&g_closure_gate_mu);
    {
        weft_api_signature_ops ops;
        memset(&ops, 0, sizeof(ops));
        ops.engine_call = mock_engine_call;
        ops.dlsym = mock_dlsym;
        ops.user = &m;
        CHECK(weft_api_signature_set_ops(ctx, &ops) == WEFT_OK);
    }
    pthread_mutex_lock(&g_closure_gate_mu);
    g_closure_gate_release = 1;
    pthread_cond_broadcast(&g_closure_gate_cv);
    pthread_mutex_unlock(&g_closure_gate_mu);
    pthread_join(th[0], NULL);
    g_closure_track = 0;
    CHECK(race[0].stub == NULL);
    CHECK(atomic_load_explicit(&g_closure_alloc_calls,
                               memory_order_relaxed) == 1);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 1);

    /* clear_ops() during closure creation must also abort publication and
     * release the unpublished closure; reinstalling ops creates it cleanly. */
    pthread_mutex_lock(&g_closure_gate_mu);
    g_closure_gate_block_on = 1;
    g_closure_gate_entered = 0;
    g_closure_gate_release = 0;
    pthread_mutex_unlock(&g_closure_gate_mu);
    atomic_store_explicit(&g_closure_alloc_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_closure_free_calls, 0, memory_order_relaxed);
    g_closure_track = 1;
    memset(&race[0], 0, sizeof(race[0]));
    race[0].ctx = ctx;
    race[0].sig = "iFiiiiii";
    race[0].entry = entry_c;
    CHECK(pthread_create(&th[0], NULL, closure_race_worker, &race[0]) == 0);
    pthread_mutex_lock(&g_closure_gate_mu);
    while (!g_closure_gate_entered)
        pthread_cond_wait(&g_closure_gate_cv, &g_closure_gate_mu);
    pthread_mutex_unlock(&g_closure_gate_mu);
    CHECK(weft_api_signature_clear_ops(ctx) == WEFT_OK);
    pthread_mutex_lock(&g_closure_gate_mu);
    g_closure_gate_release = 1;
    pthread_cond_broadcast(&g_closure_gate_cv);
    pthread_mutex_unlock(&g_closure_gate_mu);
    pthread_join(th[0], NULL);
    g_closure_track = 0;
    CHECK(race[0].stub == NULL);
    CHECK(atomic_load_explicit(&g_closure_alloc_calls,
                               memory_order_relaxed) == 1);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 1);

    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    race[0].stub = weft_method_stub(ctx, "iFiiiiii", entry_c);
    CHECK(race[0].stub != NULL);

    weft_api_signature_ctx_destroy(ctx);
    weft_dlapi_error_clear(ctx);
    pthread_mutex_destroy(&m.lock);
}

/* No permanent shared-closure/slot ceiling: signatures beyond the historical
 * 1024 shared-closure limit each get their own working closure and are all
 * released on context teardown. */
static void test_no_shared_closure_limit(void)
{
    enum { STUB_COUNT = 1030 };
    static const char kinds[5] = { 'i', 'l', 'f', 'd', 'p' };
    weft_ctx *ctx = new_ctx();
    mock_engine m;
    void **stubs;
    int i;
    int created = 0;

    CHECK(ctx != NULL);
    if (ctx == NULL)
        return;
    mock_init(&m);
    m.handler = h_add2;
    CHECK(set_mock_ops(ctx, &m) == WEFT_OK);
    stubs = (void **)calloc(STUB_COUNT, sizeof(*stubs));
    CHECK(stubs != NULL);
    if (stubs == NULL) {
        weft_api_signature_ctx_destroy(ctx);
        pthread_mutex_destroy(&m.lock);
        return;
    }
    atomic_store_explicit(&g_closure_alloc_calls, 0, memory_order_relaxed);
    atomic_store_explicit(&g_closure_free_calls, 0, memory_order_relaxed);
    g_closure_track = 1;
    for (i = 0; i < STUB_COUNT; i++) {
        char sig[8];
        unsigned x = (unsigned)i;
        int j;
        sig[0] = 'i';
        sig[1] = 'F';
        for (j = 0; j < 5; j++) {
            sig[2 + j] = kinds[x % 5u];
            x /= 5u;
        }
        sig[7] = '\0';
        stubs[i] = weft_method_stub(ctx, sig, (const void *)0x1234);
        if (stubs[i] == NULL)
            break;
        created++;
    }
    CHECK(created == STUB_COUNT);
    CHECK(atomic_load_explicit(&g_closure_alloc_calls,
                               memory_order_relaxed) == STUB_COUNT);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == 0);
    weft_api_signature_ctx_destroy(ctx);
    CHECK(atomic_load_explicit(&g_closure_free_calls,
                               memory_order_relaxed) == STUB_COUNT);
    g_closure_track = 0;
    free(stubs);
    weft_dlapi_error_clear(ctx);
    pthread_mutex_destroy(&m.lock);
}

static void test_real_engine_optional(void)
{
    if (access("libweft-engine.so", R_OK) == 0) {
        SKIP("real engine integration not exercised in 3.7 unit test "
             "(mock engine ops used); libweft-engine.so present, end-to-end "
             "real-engine wiring covered by 3.8/6.6");
    } else {
        SKIP("libweft-engine.so not present; mock engine ops used");
    }
}

static int run_method_stub_tests(void)
{
    test_method_stub_calls();
    test_dlsym_cache_errors();
    test_concurrent_cache();
    test_lifecycle_invalidation();
    test_ops_user_pin_during_dlsym_hook();
    test_retired_stubs_bounded_reclaim();
    test_stub_closure_reclaim_and_reload();
    test_x87_return_no_heap_thunk();
    test_engine_stack_no_64k_heap_alloc();
    test_sig_closure_race_and_invalidation();
    test_no_shared_closure_limit();
    test_real_engine_optional();
    test_d1_fake_and_unloaded_ctx_rejected();

    printf("method_stub tests: %d passed, %d failed, %d skipped\n",
           g_pass, g_fail, g_skip);
    return g_fail == 0 ? 0 : 1;
}

int main(void)
{
    char tmpdir[512];
    char engine_src[1200];
    char engine_so[1200];
    char bin_path[1200];
    const char *root;
    pid_t pid;
    int status;

    if (getenv("WEFT_METHOD_STUB_CHILD") != NULL)
        return run_method_stub_tests();

    root = mock_repo_root();
    if (!mock_make_tmpdir("weft_method_stub", tmpdir, sizeof(tmpdir))) {
        fprintf(stderr, "method_stub setup: cannot create temp dir\n");
        return 1;
    }
    snprintf(engine_src, sizeof(engine_src),
             "%s/tests/fixtures/mock_engine/mock_engine.c", root);
    snprintf(engine_so, sizeof(engine_so), "%s/libweft-engine.so", tmpdir);
    snprintf(bin_path, sizeof(bin_path), "%s/method_stub_child", tmpdir);
    if (mock_compile_shared(engine_src, engine_so, "") != 0 ||
        mock_copy_file("/proc/self/exe", bin_path) != 0 ||
        chmod(bin_path, 0755) != 0) {
        fprintf(stderr, "method_stub setup: mock engine/self copy failed\n");
        mock_remove_tree(tmpdir);
        return 1;
    }
    fflush(NULL);
    pid = fork();
    if (pid == 0) {
        setenv("WEFT_METHOD_STUB_CHILD", "1", 1);
        execl(bin_path, bin_path, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) {
        mock_remove_tree(tmpdir);
        return 1;
    }
    status = mock_wait_child(pid, 120000);
    mock_remove_tree(tmpdir);
    if (status == -2) {
        fprintf(stderr, "method_stub child timed out\n");
        return 1;
    }
    if (status < 0) {
        fprintf(stderr, "method_stub child wait failed\n");
        return 1;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        fprintf(stderr, "method_stub child died by signal %d\n",
                WTERMSIG(status));
    return 1;
}
