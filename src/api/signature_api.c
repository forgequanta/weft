/* Signature-aware method stub generation and per-context cache (task 3.7).
 *
 * Host-callable stubs are libffi closures (3.4). Each closure callback packs
 * host arguments into an x86_64 SysV guest frame (3.3), invokes the injected
 * engine call hook, and unpacks the guest return value back into host ABI
 * return form. Cache keys are (ctx, entry, signature); stale stubs after
 * ctx teardown/unload are marked dead and their closure code is quarantined
 * so old function pointers safe-fail without touching freed state.
 */
#include "api/signature_api.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/classify.h"
#include "abi/weft_abi.h"
#include "loader/dl_api.h"
#include "sig/weft_sig.h"
#include "stub/weft_stub.h"

#define WEFT_API_RET_TLS_SIZE 4096u
/* Stack room below entry RSP for the guest callee's own frame (locals,
 * variadic register-save area, spilled temporaries, red zone). */
#define WEFT_API_GUEST_STACK_ROOM (64u * 1024u)

typedef struct api_ctx api_ctx;

typedef struct api_stub_rec {
    api_ctx *state;
    weft_ctx *w;
    void *entry;
    char *sig_str;
    weft_sig_parsed *sig;
    weft_stub_closure *closure;
    void *code;
    unsigned char *x87_thunk; /* guest x86_64 return-capture thunk for D */
    int alive;
    unsigned long generation;
    struct api_stub_rec *next_in_cache;
    struct api_stub_rec *next_retired;
} api_stub_rec;

struct api_ctx {
    weft_ctx *w;
    weft_api_signature_ops ops;
    unsigned long generation;
    api_stub_rec *stubs;
    struct api_ctx *next;
};

static pthread_mutex_t g_api_lock = PTHREAD_MUTEX_INITIALIZER;
static api_ctx *g_ctx_list;
static api_stub_rec *g_retired_stubs;

/* Per-thread transfer buffer for >16B aggregate closure returns: libffi
 * expects the callback's return pointer to stay valid until the closure
 * trampoline copies it immediately after our callback returns. */
static _Thread_local unsigned char g_ret_tls[WEFT_API_RET_TLS_SIZE];

static void api_error(weft_ctx *w, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)weft_dlapi_error_set_v(w, fmt, ap);
    va_end(ap);
}

static void set_errbuf(char *errbuf, size_t errlen, const char *fmt, ...)
{
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
}

static char *dup_string(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p != NULL)
        memcpy(p, s, n);
    return p;
}

static void emit_le64(unsigned char *p, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++) {
        p[i] = (unsigned char)(v & 0xFFu);
        v >>= 8;
    }
}

/*
 * Build a tiny x86_64 guest thunk around a long double-returning target:
 *
 *   mov r14, [rsp]            ; save DynaCall return address
 *   movabs r10, continuation
 *   mov [rsp], r10            ; replace return address with continuation
 *   movabs r11, target
 *   jmp r11                   ; tail-call target with original rsp/args
 * continuation:
 *   fstp tbyte ptr [r15]      ; store x87 st0 result to host x87_ret buffer
 *   jmp r14                   ; return with original rsp semantics
 *
 * r15 is set by the stub callback to point at x87_ret[16]; r14/r15 are
 * callee-saved in the x86_64 SysV ABI so the target preserves them.
 */
static unsigned char *build_x87_thunk(void *target)
{
    unsigned char *b = (unsigned char *)calloc(1, 64);
    size_t o = 0;
    uintptr_t continuation;

    if (b == NULL)
        return NULL;
    continuation = (uintptr_t)(b + 0x1fu);
    /* 4c 8b 34 24 : mov r14, [rsp] */
    b[o++] = 0x4c; b[o++] = 0x8b; b[o++] = 0x34; b[o++] = 0x24;
    /* 49 ba imm64 : movabs r10, continuation */
    b[o++] = 0x49; b[o++] = 0xba;
    emit_le64(b + o, (uint64_t)continuation);
    o += 8;
    /* 4c 89 14 24 : mov [rsp], r10 */
    b[o++] = 0x4c; b[o++] = 0x89; b[o++] = 0x14; b[o++] = 0x24;
    /* 49 bb imm64 : movabs r11, target */
    b[o++] = 0x49; b[o++] = 0xbb;
    emit_le64(b + o, (uint64_t)(uintptr_t)target);
    o += 8;
    /* 41 ff e3 : jmp r11 */
    b[o++] = 0x41; b[o++] = 0xff; b[o++] = 0xe3;
    /* continuation at 0x1f: 41 db 3f (fstp tbyte ptr [r15]) */
    b[o++] = 0x41; b[o++] = 0xdb; b[o++] = 0x3f;
    /* 41 ff e6 : jmp r14 */
    b[o++] = 0x41; b[o++] = 0xff; b[o++] = 0xe6;
    return b;
}

static api_ctx *find_state_locked(weft_ctx *w)
{
    api_ctx *st;
    for (st = g_ctx_list; st != NULL; st = st->next) {
        if (st->w == w)
            return st;
    }
    return NULL;
}

static api_ctx *find_or_create_state_locked(weft_ctx *w, int *rc)
{
    api_ctx *st = find_state_locked(w);
    if (st != NULL) {
        *rc = WEFT_OK;
        return st;
    }
    st = (api_ctx *)calloc(1, sizeof(*st));
    if (st == NULL) {
        *rc = WEFT_ERR_NOMEM;
        return NULL;
    }
    st->w = w;
    st->generation = 1;
    st->next = g_ctx_list;
    g_ctx_list = st;
    *rc = WEFT_OK;
    return st;
}

/* Caller holds g_api_lock. Marks stubs dead and quarantines them so old
 * closure entry pointers remain callable and safe-fail forever. */
static void retire_stubs_locked(api_ctx *st)
{
    api_stub_rec *rec = st->stubs;
    st->stubs = NULL;
    while (rec != NULL) {
        api_stub_rec *next = rec->next_in_cache;
        rec->next_in_cache = NULL;
        __atomic_store_n(&rec->alive, 0, __ATOMIC_RELEASE);
        /* Keep x87_thunk alive with the quarantined record: old closure code
         * may still be executing concurrently with retire/invalidate. */
        rec->next_retired = g_retired_stubs;
        g_retired_stubs = rec;
        rec = next;
    }
}

void weft_api_signature_invalidate_stubs(weft_ctx *w)
{
    api_ctx **pp;
    if (w == NULL)
        return;
    pthread_mutex_lock(&g_api_lock);
    for (pp = &g_ctx_list; *pp != NULL; pp = &(*pp)->next) {
        if ((*pp)->w == w) {
            retire_stubs_locked(*pp);
            (*pp)->generation++;
            break;
        }
    }
    pthread_mutex_unlock(&g_api_lock);
}

int weft_api_signature_set_ops(weft_ctx *w, const weft_api_signature_ops *ops)
{
    api_ctx *st;
    int rc = WEFT_OK;

    if (w == NULL) {
        api_error(NULL, "weft_api_signature_set_ops: context is NULL");
        return WEFT_ERR_INVALID;
    }
    pthread_mutex_lock(&g_api_lock);
    st = find_or_create_state_locked(w, &rc);
    if (st == NULL) {
        pthread_mutex_unlock(&g_api_lock);
        api_error(w, "weft_api_signature_set_ops: out of memory");
        return rc;
    }
    retire_stubs_locked(st);
    if (ops != NULL)
        st->ops = *ops;
    else
        memset(&st->ops, 0, sizeof(st->ops));
    st->generation++;
    pthread_mutex_unlock(&g_api_lock);
    return WEFT_OK;
}

int weft_api_signature_clear_ops(weft_ctx *w)
{
    return weft_api_signature_set_ops(w, NULL);
}

void weft_api_signature_ctx_destroy(weft_ctx *w)
{
    api_ctx **pp;
    api_ctx *st = NULL;

    if (w == NULL)
        return;
    pthread_mutex_lock(&g_api_lock);
    pp = &g_ctx_list;
    while (*pp != NULL) {
        if ((*pp)->w == w) {
            st = *pp;
            *pp = st->next;
            break;
        }
        pp = &(*pp)->next;
    }
    if (st != NULL) {
        retire_stubs_locked(st);
        free(st);
    }
    pthread_mutex_unlock(&g_api_lock);
}

static int compute_stack_capacity(const weft_sig_parsed *sig, size_t *out_cap,
                                  char *errbuf, size_t errlen)
{
    size_t cap = 64;
    size_t i;

    for (i = 0; i < sig->arg_count; i++) {
        weft_abi_type_info info;
        size_t rounded, add;
        int rc = weft_abi_layout_type(&sig->args[i], &info, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        if (info.size > SIZE_MAX - 15) {
            set_errbuf(errbuf, errlen, "stub: stack size overflow");
            return WEFT_ERR_INVALID;
        }
        rounded = (info.size + 15u) & ~(size_t)15u;
        if (rounded > SIZE_MAX - 16) {
            set_errbuf(errbuf, errlen, "stub: stack size overflow");
            return WEFT_ERR_INVALID;
        }
        add = rounded + 16u;
        if (cap > SIZE_MAX - add) {
            set_errbuf(errbuf, errlen, "stub: stack size overflow");
            return WEFT_ERR_INVALID;
        }
        cap += add;
    }
    /* Keep a reasonable minimum so test/mock inspection of a small stack
     * area is always in-bounds; also satisfies 16-byte alignment slack. */
    if (cap < 512)
        cap = 512;
    *out_cap = cap;
    return WEFT_OK;
}

static int method_stub_callback(void *userdata, const weft_abi_value *args,
                                size_t arg_count, weft_abi_value *ret,
                                char *errbuf, size_t errlen)
{
    api_stub_rec *rec = (api_stub_rec *)userdata;
    weft_api_signature_ops ops;
    int have_ops = 0;
    weft_x64_type_class ret_class;
    void *sret_buf = NULL;
    size_t sret_size = 0;
    int sret_via_ops = 0;
    void *raw_stack = NULL;
    unsigned char *caller_base;
    weft_x64_call_frame frame;
    weft_guest_regs regs;
    unsigned char x87_ret[16];
    size_t stack_cap = 0;
    size_t alloc_size;
    int rc = WEFT_OK;
    int i;
    void *call_target = NULL;
    int use_x87_thunk = 0;

    if (ret != NULL) {
        memset(ret, 0, sizeof(*ret));
        ret->kind = WEFT_ABI_VALUE_VOID;
    }
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (rec == NULL)
        return WEFT_ERR_INVALID;

    if (__atomic_load_n(&rec->alive, __ATOMIC_ACQUIRE) == 0)
        return WEFT_ERR_NOT_INIT;

    pthread_mutex_lock(&g_api_lock);
    if (__atomic_load_n(&rec->alive, __ATOMIC_ACQUIRE) != 0 &&
        rec->state != NULL && rec->state->generation == rec->generation) {
        ops = rec->state->ops;
        use_x87_thunk = rec->x87_thunk != NULL;
        call_target = use_x87_thunk ? (void *)rec->x87_thunk : rec->entry;
        have_ops = 1;
    }
    pthread_mutex_unlock(&g_api_lock);
    if (!have_ops) {
        set_errbuf(errbuf, errlen, "stub: invalidated or unloaded");
        return WEFT_ERR_NOT_INIT;
    }
    if (ops.engine_call == NULL) {
        set_errbuf(errbuf, errlen, "stub: engine call hook not configured");
        api_error(rec->w, "weft_method_stub: engine call hook not configured");
        return WEFT_ERR_NOT_INIT;
    }
    if (arg_count != rec->sig->arg_count) {
        set_errbuf(errbuf, errlen,
                   "stub: argument count mismatch (got %zu, want %zu)",
                   arg_count, rec->sig->arg_count);
        api_error(rec->w, "%s", errbuf);
        return WEFT_ERR_INVALID;
    }

    memset(&ret_class, 0, sizeof(ret_class));
    rc = weft_x64_classify_type(&rec->sig->ret, &ret_class, errbuf, errlen);
    if (rc != WEFT_OK) {
        api_error(rec->w, "%s", errbuf[0] ? errbuf : "stub: return classify failed");
        goto done;
    }
    if (ret_class.is_memory) {
        sret_size = ret_class.size;
        if (ops.alloc_sret != NULL && ops.free_sret != NULL) {
            sret_buf = ops.alloc_sret(rec->w, sret_size, ops.user);
            sret_via_ops = 1;
        } else {
            sret_buf = calloc(1, sret_size > 0 ? sret_size : 1);
        }
        if (sret_buf == NULL) {
            set_errbuf(errbuf, errlen,
                       "stub: out of memory allocating sret buffer");
            api_error(rec->w, "%s", errbuf);
            rc = WEFT_ERR_NOMEM;
            goto done;
        }
    }

    rc = compute_stack_capacity(rec->sig, &stack_cap, errbuf, errlen);
    if (rc != WEFT_OK) {
        api_error(rec->w, "%s", errbuf[0] ? errbuf : "stub: stack size error");
        goto done;
    }
    if (stack_cap > SIZE_MAX - WEFT_API_GUEST_STACK_ROOM - 16u) {
        set_errbuf(errbuf, errlen, "stub: stack size overflow");
        api_error(rec->w, "%s", errbuf);
        rc = WEFT_ERR_INVALID;
        goto done;
    }
    alloc_size = WEFT_API_GUEST_STACK_ROOM + 16u + stack_cap;
    if (posix_memalign(&raw_stack, 16, alloc_size) != 0 || raw_stack == NULL) {
        raw_stack = NULL;
        set_errbuf(errbuf, errlen, "stub: out of memory allocating guest stack");
        api_error(rec->w, "%s", errbuf);
        rc = WEFT_ERR_NOMEM;
        goto done;
    }
    memset(raw_stack, 0, alloc_size);
    /* caller_base represents caller RSP before CALL (16-byte aligned) and the
     * stack arg area offset 0 (callee entry [rsp+8]). Reserve
     * WEFT_API_GUEST_STACK_ROOM bytes below caller_base for the guest callee's
     * own downward-growing stack frame; the 8 bytes before entry RSP hold the
     * placeholder return address. */
    caller_base = (unsigned char *)raw_stack + WEFT_API_GUEST_STACK_ROOM + 16u;
    *(uint64_t *)(caller_base - 8) = 0;

    memset(&frame, 0, sizeof(frame));
    frame.stack = caller_base;
    frame.stack_size = stack_cap;
    rc = weft_x64_pack_call(rec->sig, args, sret_buf, sret_size, &frame,
                            errbuf, errlen);
    if (rc != WEFT_OK) {
        api_error(rec->w, "%s", errbuf[0] ? errbuf : "stub: argument packing failed");
        goto done;
    }

    memset(&regs, 0, sizeof(regs));
    regs.rdi = frame.iregs[0];
    regs.rsi = frame.iregs[1];
    regs.rdx = frame.iregs[2];
    regs.rcx = frame.iregs[3];
    regs.r8 = frame.iregs[4];
    regs.r9 = frame.iregs[5];
    for (i = 0; i < 8; i++) {
        regs.xmm[i][0] = frame.xmm[i][0];
        regs.xmm[i][1] = frame.xmm[i][1];
    }
    regs.rax = frame.rax; /* AL = SSE register count used by args */
    regs.rsp = (uint64_t)(uintptr_t)(caller_base - 8);

    memset(x87_ret, 0, sizeof(x87_ret));
    if (use_x87_thunk) {
        regs.r15 = (uint64_t)(uintptr_t)x87_ret;
    }
    rc = ops.engine_call(rec->w, call_target, &regs, x87_ret, ops.user);
    if (rc != WEFT_OK) {
        set_errbuf(errbuf, errlen, "stub: engine call failed (%d)", rc);
        if (!weft_dlapi_error_is_set(rec->w))
            api_error(rec->w, "%s", errbuf);
        goto done;
    }

    frame.rax = regs.rax;
    frame.rdx = regs.rdx;
    frame.xmm_ret[0][0] = regs.xmm[0][0];
    frame.xmm_ret[0][1] = regs.xmm[0][1];
    frame.xmm_ret[1][0] = regs.xmm[1][0];
    frame.xmm_ret[1][1] = regs.xmm[1][1];
    memcpy(frame.x87_ret, x87_ret, sizeof(frame.x87_ret));

    rc = weft_x64_unpack_return(&rec->sig->ret, &frame, ret, errbuf, errlen);
    if (rc != WEFT_OK) {
        api_error(rec->w, "%s", errbuf[0] ? errbuf : "stub: return unpack failed");
        goto done;
    }
    if (ret->kind == WEFT_ABI_VALUE_MEMORY && ret->size > 16) {
        if (ret->ptr == NULL || ret->size > sizeof(g_ret_tls)) {
            set_errbuf(errbuf, errlen,
                       "stub: aggregate return of %zu bytes exceeds transfer "
                       "buffer",
                       ret->size);
            api_error(rec->w, "%s", errbuf);
            rc = WEFT_ERR_UNSUPPORTED;
            goto done;
        }
        memcpy(g_ret_tls, ret->ptr, ret->size);
        ret->ptr = g_ret_tls;
    }

done:
    free(raw_stack);
    if (sret_buf != NULL) {
        if (sret_via_ops && ops.free_sret != NULL)
            ops.free_sret(rec->w, sret_buf, ops.user);
        else
            free(sret_buf);
    }
    return rc;
}

static int stub_type_contains_long_double(const weft_sig_type *t,
                                          unsigned depth)
{
    size_t i;
    if (t == NULL || depth > 32)
        return 0;
    if (t->kind == WEFT_SIG_LONG_DOUBLE)
        return 1;
    if (t->kind == WEFT_SIG_STRUCT || t->kind == WEFT_SIG_UNION) {
        for (i = 0; i < t->field_count; i++) {
            if (stub_type_contains_long_double(&t->fields[i].type, depth + 1))
                return 1;
        }
    }
    return 0;
}

static int signature_supported_for_stub(const weft_sig_parsed *sig,
                                        char *errbuf, size_t errlen)
{
    size_t i;

    if (sig->is_variadic) {
        set_errbuf(errbuf, errlen,
                   "host stubs with variadic 'V' are not supported by static "
                   "libffi closures");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (sig->ret.kind == WEFT_SIG_VAARGS || sig->ret.kind == WEFT_SIG_VA_LIST) {
        set_errbuf(errbuf, errlen,
                   "va_list/variadic return type is not supported for stubs");
        return WEFT_ERR_UNSUPPORTED;
    }
    if ((sig->ret.kind == WEFT_SIG_STRUCT || sig->ret.kind == WEFT_SIG_UNION) &&
        stub_type_contains_long_double(&sig->ret, 0)) {
        set_errbuf(errbuf, errlen,
                   "aggregate containing long double is not supported for stubs");
        return WEFT_ERR_UNSUPPORTED;
    }
    for (i = 0; i < sig->arg_count; i++) {
        if (sig->args[i].kind == WEFT_SIG_VAARGS) {
            set_errbuf(errbuf, errlen,
                       "unexpected variadic marker in argument list");
            return WEFT_ERR_UNSUPPORTED;
        }
        if (sig->args[i].kind == WEFT_SIG_VA_LIST &&
            i + 1u != sig->arg_count) {
            set_errbuf(errbuf, errlen,
                       "va_list 'A' is only supported as the final parameter");
            return WEFT_ERR_UNSUPPORTED;
        }
        if ((sig->args[i].kind == WEFT_SIG_STRUCT ||
             sig->args[i].kind == WEFT_SIG_UNION) &&
            stub_type_contains_long_double(&sig->args[i], 0)) {
            set_errbuf(errbuf, errlen,
                       "aggregate containing long double is not supported for stubs");
            return WEFT_ERR_UNSUPPORTED;
        }
    }
    return WEFT_OK;
}

static void free_record_partial(api_stub_rec *rec)
{
    if (rec == NULL)
        return;
    if (rec->closure != NULL)
        weft_stub_closure_destroy(rec->closure);
    if (rec->sig != NULL)
        weft_sig_free(rec->sig);
    free(rec->sig_str);
    free(rec->x87_thunk);
    free(rec);
}

void *weft_method_stub(weft_ctx *w, const char *signature, const void *entry)
{
    api_ctx *st;
    api_stub_rec *rec;
    weft_sig_parsed *sig = NULL;
    char err[256];
    char local_err[256];
    int rc = WEFT_OK;
    void *result = NULL;

    weft_dlapi_error_clear(w);
    if (w == NULL || signature == NULL || entry == NULL) {
        api_error(w, "weft_method_stub: %s is NULL",
                  w == NULL ? "context" : (signature == NULL ? "signature"
                                                             : "entry"));
        return NULL;
    }

    pthread_mutex_lock(&g_api_lock);
    st = find_or_create_state_locked(w, &rc);
    if (st == NULL) {
        pthread_mutex_unlock(&g_api_lock);
        api_error(w, "weft_method_stub: out of memory");
        return NULL;
    }
    /* Cache lookup keyed by (ctx state, entry, signature string). */
    for (rec = st->stubs; rec != NULL; rec = rec->next_in_cache) {
        if (rec->entry == entry &&
            __atomic_load_n(&rec->alive, __ATOMIC_ACQUIRE) != 0 &&
            strcmp(rec->sig_str, signature) == 0) {
            result = rec->code;
            pthread_mutex_unlock(&g_api_lock);
            return result;
        }
    }

    err[0] = '\0';
    rc = weft_sig_parse(signature, &sig, err, sizeof(err));
    if (rc != WEFT_OK) {
        pthread_mutex_unlock(&g_api_lock);
        api_error(w, "weft_method_stub: invalid signature '%s': %s",
                  signature, err);
        return NULL;
    }
    {
        size_t slen = strlen(signature);
        if (slen == 0 || signature[slen - 1] == 'F') {
            weft_sig_free(sig);
            pthread_mutex_unlock(&g_api_lock);
            api_error(w,
                      "weft_method_stub: invalid signature '%s': missing "
                      "argument type list (use 'v' for no arguments)",
                      signature);
            return NULL;
        }
    }
    rc = signature_supported_for_stub(sig, local_err, sizeof(local_err));
    if (rc != WEFT_OK) {
        weft_sig_free(sig);
        pthread_mutex_unlock(&g_api_lock);
        api_error(w, "weft_method_stub: %s", local_err);
        return NULL;
    }

    rec = (api_stub_rec *)calloc(1, sizeof(*rec));
    if (rec == NULL) {
        weft_sig_free(sig);
        pthread_mutex_unlock(&g_api_lock);
        api_error(w, "weft_method_stub: out of memory");
        return NULL;
    }
    rec->sig_str = dup_string(signature);
    if (rec->sig_str == NULL) {
        free(rec);
        weft_sig_free(sig);
        pthread_mutex_unlock(&g_api_lock);
        api_error(w, "weft_method_stub: out of memory");
        return NULL;
    }
    rec->sig = sig; /* ownership transfers to record */
    sig = NULL;
    rec->w = w;
    rec->entry = (void *)entry;
    rec->state = st;
    rec->generation = st->generation;
    if (st->ops.engine_call == NULL) {
        free_record_partial(rec);
        pthread_mutex_unlock(&g_api_lock);
        api_error(w, "weft_method_stub: engine call hook not configured");
        return NULL;
    }
    if (rec->sig->ret.kind == WEFT_SIG_LONG_DOUBLE) {
        rec->x87_thunk = build_x87_thunk(rec->entry);
        if (rec->x87_thunk == NULL) {
            free_record_partial(rec);
            pthread_mutex_unlock(&g_api_lock);
            api_error(w, "weft_method_stub: out of memory building x87 thunk");
            return NULL;
        }
    }

    err[0] = '\0';
    rc = weft_stub_closure_create(rec->sig, method_stub_callback, rec,
                                  &rec->closure, err, sizeof(err));
    if (rc != WEFT_OK) {
        free_record_partial(rec);
        pthread_mutex_unlock(&g_api_lock);
        api_error(w, "weft_method_stub: cannot create host stub: %s", err);
        return NULL;
    }
    rec->code = weft_stub_closure_entry(rec->closure);
    if (rec->code == NULL) {
        free_record_partial(rec);
        pthread_mutex_unlock(&g_api_lock);
        api_error(w, "weft_method_stub: closure entry is NULL");
        return NULL;
    }
    __atomic_store_n(&rec->alive, 1, __ATOMIC_RELEASE);
    rec->next_in_cache = st->stubs;
    st->stubs = rec;
    result = rec->code;
    pthread_mutex_unlock(&g_api_lock);
    return result;
}

void *weft_dlsym_with_signature(weft_ctx *w, void *handle, const char *name,
                                const char *signature)
{
    weft_api_signature_ops ops;
    api_ctx *st;
    void *entry = NULL;
    int rc = WEFT_OK;
    int have_dlsym = 0;

    weft_dlapi_error_clear(w);
    if (w == NULL || name == NULL || name[0] == '\0' || signature == NULL) {
        api_error(w, "weft_dlsym_with_signature: invalid parameter (%s)",
                  w == NULL ? "context NULL" :
                  (name == NULL || name[0] == '\0') ? "symbol name empty" :
                  "signature NULL");
        return NULL;
    }

    memset(&ops, 0, sizeof(ops));
    pthread_mutex_lock(&g_api_lock);
    st = find_state_locked(w);
    if (st != NULL) {
        ops = st->ops;
        have_dlsym = ops.dlsym != NULL;
    }
    pthread_mutex_unlock(&g_api_lock);

    if (have_dlsym) {
        rc = ops.dlsym(w, handle, name, &entry, ops.user);
        if (rc != WEFT_OK || entry == NULL) {
            api_error(w,
                      "weft_dlsym_with_signature: failed to resolve '%s' "
                      "(rc=%d)",
                      name, rc);
            return NULL;
        }
    } else {
        /* Fall back to shared loader/dl_api dlsym hook if configured. */
        entry = weft_dlapi_dlsym(w, handle, name);
        if (entry == NULL)
            return NULL;
    }
    return weft_method_stub(w, signature, entry);
}

void weft_signature_after_fork(void)
{
    pthread_mutex_init(&g_api_lock, NULL);
}
