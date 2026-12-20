/* Variadic hostfunc semantics (task 4.4).
 *
 * Connects the task 3.5 runtime-signature / policy / x86_64 va_list models
 * with the task 4.2 guest-frame dispatcher and libffi host call stub. It is
 * an additive extension so 4.2 files remain untouched.
 */
#include "bridge/vaargs.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/frame.h"
#include "abi/vaargs.h"
#include "stub/weft_stub.h"

#if defined(__loongarch__) || defined(__loongarch64)
_Static_assert(sizeof(va_list) == 8,
               "LoongArch64 host va_list must be pointer-sized");
_Static_assert(_Alignof(va_list) == 8,
               "LoongArch64 host va_list alignment must be 8");
#endif

#define WEFT_HOST_VA_LIST_SLOT_SIZE 8u

static void set_error(char *errbuf, size_t errlen, const char *fmt, ...)
{
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
}

static weft_abi_value make_int_value(uint64_t v)
{
    weft_abi_value x;
    memset(&x, 0, sizeof(x));
    x.kind = WEFT_ABI_VALUE_INT;
    x.u64 = v;
    return x;
}

static uint64_t read_le_n(const unsigned char *p, size_t n)
{
    uint64_t v = 0;
    size_t i;

    if (n > 8)
        n = 8;
    for (i = 0; i < n; i++)
        v |= ((uint64_t)p[i]) << (8u * i);
    return v;
}

static void write_le8(unsigned char *p, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++)
        p[i] = (unsigned char)((v >> (8u * i)) & 0xFFu);
}

static int value_as_ctx(const weft_abi_value *v, uint64_t *out)
{
    if (v->kind == WEFT_ABI_VALUE_INT || v->kind == WEFT_ABI_VALUE_F32 ||
        v->kind == WEFT_ABI_VALUE_F64) {
        *out = v->u64;
        return WEFT_OK;
    }
    if (v->kind == WEFT_ABI_VALUE_MEMORY && v->size <= 8) {
        const unsigned char *p = v->ptr != NULL ? (const unsigned char *)v->ptr
                                                : v->bytes;
        *out = read_le_n(p, v->size);
        return WEFT_OK;
    }
    return WEFT_ERR_UNSUPPORTED;
}

/* Build a unified guest frame view from a bridge frame: no eager 4096-byte
 * stack pre-read; stack slots are read lazily through mem_ops (or direct
 * memory with bounds checks). */
static int prepare_frame_view(const weft_bridge_frame *in,
                              weft_frame_view *view, char *errbuf,
                              size_t errlen)
{
    int i;

    memset(view, 0, sizeof(*view));
    view->iregs[0] = in->regs.rdi;
    view->iregs[1] = in->regs.rsi;
    view->iregs[2] = in->regs.rdx;
    view->iregs[3] = in->regs.rcx;
    view->iregs[4] = in->regs.r8;
    view->iregs[5] = in->regs.r9;
    for (i = 0; i < 8; i++) {
        view->xmm[i][0] = in->regs.xmm[i][0];
        view->xmm[i][1] = in->regs.xmm[i][1];
    }
    if (in->regs.rsp != 0) {
        if (in->regs.rsp > UINT64_MAX - 8u) {
            set_error(errbuf, errlen, "vaargs: guest rsp overflow");
            return WEFT_ERR_INVALID;
        }
        view->stack_addr = in->regs.rsp + 8u;
    }
    view->stack_lo = in->stack_lo;
    view->stack_hi = in->stack_hi;
    if (view->stack_lo == 0 && view->stack_hi == 0) {
        /* Engine callback dispatch fills real guest stack bounds in the
         * reserved weft_guest_regs tail; bridge frames may be constructed
         * from regs alone without duplicating them. */
        view->stack_lo = in->regs.guest_stack_lo;
        view->stack_hi = in->regs.guest_stack_hi;
    }
    view->guest_lo = in->guest_lo;
    view->guest_hi = in->guest_hi;
    view->mem.user = in->mem.user;
    view->mem.read = in->mem.read;
    view->mem.write = in->mem.write;
    view->allow_va_list_ptr = 1;
    return WEFT_OK;
}

static int get_sret_addr(const weft_sig_type *ret_type,
                         const weft_bridge_frame *in, uint64_t *out,
                         char *errbuf, size_t errlen)
{
    weft_x64_type_class cls;
    int rc;

    *out = 0;
    rc = weft_x64_classify_type(ret_type, &cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (cls.is_memory) {
        if (in->regs.rdi == 0) {
            set_error(errbuf, errlen,
                      "vaargs: MEMORY return requires hidden sret pointer");
            return WEFT_ERR_INVALID;
        }
        *out = in->regs.rdi;
    }
    return WEFT_OK;
}

static int materialize_values(weft_abi_value *vals, size_t nargs,
                              void ***owned_out, char *errbuf, size_t errlen)
{
    void **owned = NULL;
    size_t i;

    *owned_out = NULL;
    if (nargs == 0)
        return WEFT_OK;
    owned = (void **)calloc(nargs, sizeof(*owned));
    if (owned == NULL) {
        set_error(errbuf, errlen, "vaargs: out of memory");
        return WEFT_ERR_NOMEM;
    }
    for (i = 0; i < nargs; i++) {
        if (vals[i].kind != WEFT_ABI_VALUE_MEMORY)
            continue;
        if (vals[i].ptr != NULL)
            continue;
        if (vals[i].size > 16) {
            free(owned);
            set_error(errbuf, errlen,
                      "vaargs: aggregate argument %zu has no backing memory",
                      i);
            return WEFT_ERR_INVALID;
        }
        {
            size_t sz = vals[i].size > 0 ? vals[i].size : 1;
            unsigned char *buf = (unsigned char *)calloc(1, sz);
            if (buf == NULL) {
                free(owned);
                set_error(errbuf, errlen, "vaargs: out of memory");
                return WEFT_ERR_NOMEM;
            }
            if (vals[i].size > 0)
                memcpy(buf, vals[i].bytes, vals[i].size);
            vals[i].ptr = buf;
            owned[i] = buf;
        }
    }
    *owned_out = owned;
    return WEFT_OK;
}

static void release_owned_values(void **owned, size_t nargs)
{
    size_t i;
    if (owned == NULL)
        return;
    for (i = 0; i < nargs; i++)
        free(owned[i]);
    free(owned);
}

static int call_host_types(const void *fn, const weft_sig_type *ret_type,
                           const weft_sig_type *types, size_t nargs,
                           size_t nfixed, weft_abi_value *vals,
                           uint64_t sret_addr, const weft_bridge_frame *in,
                           weft_bridge_frame *out, char *errbuf, size_t errlen)
{
    weft_stub_cif *cif = NULL;
    weft_abi_value ret_out;
    weft_x64_type_class ret_cls;
    void **owned = NULL;
    unsigned char *agg_buf = NULL;
    size_t agg_size = 0;
    int rc;

    memset(&ret_out, 0, sizeof(ret_out));
    rc = weft_x64_classify_type(ret_type, &ret_cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (ret_cls.is_memory) {
        if (sret_addr == 0) {
            set_error(errbuf, errlen,
                      "vaargs: MEMORY return requires hidden sret pointer");
            return WEFT_ERR_INVALID;
        }
        agg_size = ret_cls.size > 0 ? ret_cls.size : 1;
        agg_buf = (unsigned char *)calloc(1, agg_size);
        if (agg_buf == NULL) {
            set_error(errbuf, errlen, "vaargs: out of memory");
            return WEFT_ERR_NOMEM;
        }
        ret_out.kind = WEFT_ABI_VALUE_MEMORY;
        ret_out.ptr = agg_buf;
        ret_out.size = agg_size;
    }

    rc = materialize_values(vals, nargs, &owned, errbuf, errlen);
    if (rc != WEFT_OK) {
        free(agg_buf);
        return rc;
    }

    rc = weft_stub_cif_from_types_cached(ret_type, types, nargs, nfixed, &cif,
                                         errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;
    rc = weft_stub_cif_call(cif, (void *)(uintptr_t)fn, vals, &ret_out, errbuf,
                            errlen);
    if (rc != WEFT_OK)
        goto done;
    rc = weft_bridge_pack_return(ret_type, &ret_out, sret_addr,
                                 in != NULL ? &in->mem : NULL, in, out, errbuf,
                                 errlen);

done:
    weft_stub_cif_destroy(cif);
    release_owned_values(owned, nargs);
    free(agg_buf);
    return rc;
}

static int call_sig_callback(const weft_reg_entry *meta, uint64_t ctx_bits,
                             char *out_sig, size_t out_sig_size,
                             char *errbuf, size_t errlen)
{
    weft_abi_value cb_args[2];
    weft_abi_value cb_ret;
    int rc;

    if (out_sig_size == 0) {
        set_error(errbuf, errlen, "vaargs: empty runtime signature buffer");
        return WEFT_ERR_INVALID;
    }
    memset(out_sig, 0, out_sig_size);
    cb_args[0] = make_int_value(ctx_bits);
    cb_args[1] = make_int_value((uint64_t)(uintptr_t)out_sig);
    memset(&cb_ret, 0, sizeof(cb_ret));
    rc = weft_stub_call((void *)(uintptr_t)meta->c_entry, meta->c_parsed,
                        cb_args, &cb_ret, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    out_sig[out_sig_size - 1] = '\0';
    if (out_sig[0] == '\0') {
        set_error(errbuf, errlen,
                  "vaargs: runtime signature callback returned empty string");
        return WEFT_ERR_SIGNATURE;
    }
    return WEFT_OK;
}

static int unpack_fixed_for_ctx(const weft_sig_parsed *fixed_sig,
                                int has_a_tail, const weft_bridge_frame *in,
                                weft_abi_value **out_vals,
                                size_t *out_count, char *errbuf,
                                size_t errlen)
{
    weft_sig_parsed tmp = *fixed_sig;
    weft_sig_type *tmp_args = NULL;
    uint64_t ignored_sret = 0;
    int rc;

    if (has_a_tail) {
        size_t i;
        tmp_args = (weft_sig_type *)calloc(
            fixed_sig->arg_count, sizeof(*tmp_args));
        if (tmp_args == NULL) {
            set_error(errbuf, errlen, "vaargs: out of memory");
            return WEFT_ERR_NOMEM;
        }
        for (i = 0; i < fixed_sig->arg_count; i++) {
            tmp_args[i] = fixed_sig->args[i];
            if (tmp_args[i].kind == WEFT_SIG_VA_LIST) {
                tmp_args[i].kind = WEFT_SIG_PTR;
                tmp_args[i].array_count = 1;
                tmp_args[i].fields = NULL;
                tmp_args[i].field_count = 0;
            }
        }
        tmp.args = tmp_args;
        tmp.is_variadic = 0;
    }
    rc = weft_bridge_unpack_args(&tmp, in, out_vals, out_count, &ignored_sret,
                                 errbuf, errlen);
    free(tmp_args);
    return rc;
}

static int build_host_va_list(const weft_sig_type *runtime_types, size_t n,
                              const weft_abi_value *vals,
                              unsigned char **out_buf, char *errbuf,
                              size_t errlen);

static int handle_callback_fields(const void *entry,
                                  const weft_reg_entry *meta,
                                  const char *fixed_signature,
                                  const weft_sig_parsed *fixed_sig,
                                  const weft_bridge_frame *in,
                                  weft_bridge_frame *out, char *errbuf,
                                  size_t errlen)
{
    const void *host_fn = entry != NULL ? entry : meta->host_entry;
    weft_abi_value *fixed_vals = NULL;
    weft_abi_value *decoded = NULL;
    weft_sig_type *host_types = NULL;
    unsigned char *va_buf = NULL;
    weft_frame_view xf;
    weft_vaargs_plan plan;
    int has_a_tail;
    size_t named_count, ctx_idx;
    uint64_t ctx_bits = 0;
    uint64_t sret_addr = 0;
    size_t fixed_count = 0, decoded_count = 0;
    size_t total = 0, frame_fixed_count, runtime_count;
    char out_sig[512];
    int rc;
    int plan_cb_index;

    memset(&plan, 0, sizeof(plan));
    has_a_tail = !fixed_sig->is_variadic && fixed_sig->arg_count > 0 &&
                 fixed_sig->args[fixed_sig->arg_count - 1].kind ==
                     WEFT_SIG_VA_LIST;
    named_count = fixed_sig->arg_count - (has_a_tail ? 1u : 0u);

    if (meta == NULL) {
        set_error(errbuf, errlen,
                  "vaargs: variadic signature requires callback metadata");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (meta->c_entry == NULL || meta->c_parsed == NULL) {
        set_error(errbuf, errlen,
                  "vaargs: callback metadata missing c_entry/c_parsed");
        return WEFT_ERR_INVALID;
    }
    if (meta->c_parsed->arg_count != 2 ||
        meta->c_parsed->args[0].kind != WEFT_SIG_PTR ||
        meta->c_parsed->args[1].kind != WEFT_SIG_PTR) {
        set_error(errbuf, errlen,
                  "vaargs: callback signature must be vFpp-style "
                  "(two pointer args)");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (meta->callback_mode == WEFT_REG_CALLBACK_ARG) {
        if (meta->callback_arg_index < 0 ||
            (size_t)meta->callback_arg_index >= named_count) {
            set_error(errbuf, errlen,
                      "vaargs: callback_arg_index %d out of range for %zu "
                      "named fixed args",
                      meta->callback_arg_index, named_count);
            return WEFT_ERR_INVALID;
        }
        ctx_idx = (size_t)meta->callback_arg_index;
        plan_cb_index = meta->callback_arg_index;
    } else if (meta->callback_mode == WEFT_REG_CALLBACK_SIGNATURE) {
        if (named_count == 0) {
            set_error(errbuf, errlen,
                      "vaargs: with_callback requires a named fixed arg for "
                      "ctx");
            return WEFT_ERR_INVALID;
        }
        ctx_idx = named_count - 1u;
        plan_cb_index = -1;
    } else {
        set_error(errbuf, errlen, "vaargs: unsupported callback mode %d",
                  (int)meta->callback_mode);
        return WEFT_ERR_UNSUPPORTED;
    }

    rc = unpack_fixed_for_ctx(fixed_sig, has_a_tail, in, &fixed_vals,
                              &fixed_count, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (ctx_idx >= fixed_count) {
        weft_bridge_values_free(fixed_vals, fixed_count);
        set_error(errbuf, errlen, "vaargs: callback ctx index out of range");
        return WEFT_ERR_INVALID;
    }
    rc = value_as_ctx(&fixed_vals[ctx_idx], &ctx_bits);
    if (rc != WEFT_OK) {
        weft_bridge_values_free(fixed_vals, fixed_count);
        set_error(errbuf, errlen,
                  "vaargs: selected fixed callback ctx arg is not scalar");
        return rc;
    }
    weft_bridge_values_free(fixed_vals, fixed_count);
    fixed_vals = NULL;

    rc = call_sig_callback(meta, ctx_bits, out_sig, sizeof(out_sig), errbuf,
                           errlen);
    if (rc != WEFT_OK)
        return rc;

    rc = weft_vaargs_plan_parse(fixed_signature, out_sig, plan_cb_index, &plan,
                                errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    rc = prepare_frame_view(in, &xf, errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;

    frame_fixed_count = plan.frame_fixed_count;
    runtime_count = plan.runtime->arg_count;
    if (frame_fixed_count > 2u * WEFT_SIG_MAX_ARGS ||
        runtime_count > 2u * WEFT_SIG_MAX_ARGS ||
        frame_fixed_count > SIZE_MAX - runtime_count) {
        set_error(errbuf, errlen, "vaargs: too many arguments");
        rc = WEFT_ERR_UNSUPPORTED;
        goto done;
    }
    total = frame_fixed_count + runtime_count;
    if (total > 0) {
        decoded = (weft_abi_value *)calloc(total, sizeof(*decoded));
        if (decoded == NULL) {
            set_error(errbuf, errlen, "vaargs: out of memory");
            rc = WEFT_ERR_NOMEM;
            goto done;
        }
    }
    rc = weft_vaargs_decode_plan_view(&plan, &xf, decoded, total,
                                      &decoded_count, 1, errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;
    if (decoded_count != total) {
        set_error(errbuf, errlen,
                  "vaargs: decoded %zu args, expected %zu", decoded_count,
                  total);
        rc = WEFT_ERR_INVALID;
        goto done;
    }

    rc = get_sret_addr(&plan.fixed->ret, in, &sret_addr, errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;

    if (plan.tail_is_va_list) {
        /* Convert decoded runtime values into a host-native va_list value
         * (LoongArch64 passes va_list as a pointer to its argument save
         * area) and pass it as the trailing A argument. */
        if (frame_fixed_count == 0) {
            set_error(errbuf, errlen,
                      "vaargs: A-tail signature has no va_list frame arg");
            rc = WEFT_ERR_INVALID;
            goto done;
        }
        rc = build_host_va_list(plan.runtime->args, runtime_count,
                                decoded + frame_fixed_count, &va_buf, errbuf,
                                errlen);
        if (rc != WEFT_OK)
            goto done;
        decoded[frame_fixed_count - 1] =
            make_int_value((uint64_t)(uintptr_t)va_buf);
        rc = call_host_types(host_fn, &plan.fixed->ret,
                             plan.fixed->args, frame_fixed_count,
                             frame_fixed_count, decoded, sret_addr, in, out,
                             errbuf, errlen);
        goto done;
    }

    /* V-tail: fixed args keep their types; runtime args are promoted
     * (float->double, small ints->int) for the host variadic CIF. */
    if (total > 0) {
        size_t i;
        host_types = (weft_sig_type *)calloc(total, sizeof(*host_types));
        if (host_types == NULL) {
            set_error(errbuf, errlen, "vaargs: out of memory");
            rc = WEFT_ERR_NOMEM;
            goto done;
        }
        for (i = 0; i < frame_fixed_count; i++)
            host_types[i] = plan.fixed->args[i];
        for (i = 0; i < runtime_count; i++) {
            rc = weft_va_promote_type(&plan.runtime->args[i],
                                      &host_types[frame_fixed_count + i],
                                      errbuf, errlen);
            if (rc != WEFT_OK)
                goto done;
        }
    }
    rc = call_host_types(host_fn, &plan.fixed->ret, host_types, total,
                         plan.named_count, decoded, sret_addr, in, out, errbuf,
                         errlen);

done:
    free(va_buf);
    free(host_types);
    if (decoded != NULL)
        weft_frame_values_free(decoded, total);
    free(decoded);
    weft_vaargs_plan_destroy(&plan);
    return rc;
}

/* Build a host-native LoongArch64 va_list image from decoded promoted
 * variadic values. On LoongArch64 va_list is a pointer to packed 8-byte
 * argument slots; scalar ints/pointers/doubles fit this image.
 *
 * Bounds: the allocation carries n declared slots plus one extra sentinel
 * slot so a host function that reads one va_arg beyond the runtime signature
 * stays inside the owned buffer instead of touching out-of-bounds memory.
 * Unsupported host layouts fail explicitly without calling the host function. */
static int build_host_va_list(const weft_sig_type *runtime_types, size_t n,
                              const weft_abi_value *vals,
                              unsigned char **out_buf, char *errbuf,
                              size_t errlen)
{
    unsigned char *buf;
    size_t slots;
    size_t bytes;
    size_t i;

    *out_buf = NULL;
#if !defined(__loongarch__) && !defined(__loongarch64)
    (void)runtime_types;
    (void)n;
    (void)vals;
    set_error(errbuf, errlen,
              "vaargs: host va_list construction is only supported on "
              "LoongArch64 (sizeof(va_list)=%zu, align=%zu)",
              sizeof(va_list), _Alignof(va_list));
    return WEFT_ERR_UNSUPPORTED;
#else
    if (n > WEFT_SIG_MAX_ARGS) {
        set_error(errbuf, errlen,
                  "vaargs: too many runtime variadic arguments for host "
                  "va_list (%zu > max %u)",
                  n, (unsigned)WEFT_SIG_MAX_ARGS);
        return WEFT_ERR_UNSUPPORTED;
    }
    if (n > SIZE_MAX / WEFT_HOST_VA_LIST_SLOT_SIZE - 1u) {
        set_error(errbuf, errlen,
                  "vaargs: host va_list slot count overflow");
        return WEFT_ERR_INVALID;
    }
    slots = n + 1u; /* declared slots + one sentinel slot */
    bytes = slots * WEFT_HOST_VA_LIST_SLOT_SIZE;
    buf = (unsigned char *)calloc(1, bytes);
    if (buf == NULL) {
        set_error(errbuf, errlen, "vaargs: out of memory");
        return WEFT_ERR_NOMEM;
    }
    if (((uintptr_t)buf % _Alignof(va_list)) != 0) {
        free(buf);
        set_error(errbuf, errlen,
                  "vaargs: host va_list buffer alignment mismatch");
        return WEFT_ERR_INVALID;
    }
    for (i = 0; i < n; i++) {
        const weft_abi_value *v = &vals[i];
        uint64_t bits = 0;
        if (runtime_types != NULL && runtime_types[i].kind ==
                                         WEFT_SIG_LONG_DOUBLE) {
            free(buf);
            set_error(errbuf, errlen,
                      "vaargs: long double inside host va_list conversion is "
                      "unsupported");
            return WEFT_ERR_UNSUPPORTED;
        }
        switch (v->kind) {
        case WEFT_ABI_VALUE_INT:
        case WEFT_ABI_VALUE_F64:
            bits = v->u64;
            break;
        case WEFT_ABI_VALUE_F32: {
            float f;
            double d;
            uint32_t fbits = (uint32_t)v->u64;
            memcpy(&f, &fbits, sizeof(f));
            d = (double)f;
            memcpy(&bits, &d, sizeof(d));
            break;
        }
        case WEFT_ABI_VALUE_MEMORY:
            free(buf);
            set_error(errbuf, errlen,
                      "vaargs: aggregate argument inside host va_list "
                      "conversion is unsupported");
            return WEFT_ERR_UNSUPPORTED;
        default:
            free(buf);
            set_error(errbuf, errlen,
                      "vaargs: unsupported value kind in host va_list");
            return WEFT_ERR_UNSUPPORTED;
        }
        write_le8(buf + i * WEFT_HOST_VA_LIST_SLOT_SIZE, bits);
    }
    write_le8(buf + n * WEFT_HOST_VA_LIST_SLOT_SIZE,
              WEFT_HOST_VA_LIST_SENTINEL);
    *out_buf = buf;
    return WEFT_OK;
#endif
}

static int handle_policy(const void *entry,
                         const weft_reg_entry *meta,
                         const char *fixed_signature,
                         const weft_sig_parsed *fixed_sig,
                         const weft_bridge_frame *in, weft_bridge_frame *out,
                         char *errbuf, size_t errlen)
{
    const void *host_fn = entry != NULL ? entry : meta->host_entry;
    weft_vaargs_plan plan;
    weft_frame_view xf;
    weft_abi_value *values = NULL;
    weft_sig_type *host_types = NULL;
    uint64_t sret_addr = 0;
    size_t count = 0;
    size_t capacity = WEFT_SIG_MAX_ARGS;
    size_t i;
    int rc;

    memset(&plan, 0, sizeof(plan));
    if (meta->vaargs_policy == WEFT_VAARGS_NONE) {
        set_error(errbuf, errlen,
                  "vaargs: variadic signature requires runtime-signature "
                  "callback or NULL_TERMINATED vaargs policy");
        return WEFT_ERR_UNSUPPORTED;
    }
    rc = weft_vaargs_plan_parse_policy(fixed_signature, meta->vaargs_policy,
                                       meta->vaargs_type,
                                       meta->include_terminator, &plan, errbuf,
                                       errlen);
    if (rc != WEFT_OK)
        return rc;

    rc = prepare_frame_view(in, &xf, errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;

    values = (weft_abi_value *)calloc(capacity, sizeof(*values));
    if (values == NULL) {
        set_error(errbuf, errlen, "vaargs: out of memory");
        rc = WEFT_ERR_NOMEM;
        goto done;
    }
    rc = weft_vaargs_apply_policy_view(&plan, &xf, values, capacity, &count,
                                       1, errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;

    rc = get_sret_addr(&plan.fixed->ret, in, &sret_addr, errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;

    if (count > 0) {
        host_types = (weft_sig_type *)calloc(count, sizeof(*host_types));
        if (host_types == NULL) {
            set_error(errbuf, errlen, "vaargs: out of memory");
            rc = WEFT_ERR_NOMEM;
            goto done;
        }
        for (i = 0; i < count; i++) {
            if (i < plan.named_count) {
                host_types[i] = plan.fixed->args[i];
            } else {
                memset(&host_types[i], 0, sizeof(host_types[i]));
                host_types[i].kind = WEFT_SIG_PTR;
                host_types[i].array_count = 1;
            }
        }
    }
    rc = call_host_types(host_fn, &plan.fixed->ret, host_types, count,
                         plan.named_count, values, sret_addr, in, out, errbuf,
                         errlen);

done:
    free(host_types);
    if (values != NULL)
        weft_frame_values_free(values, capacity);
    free(values);
    weft_vaargs_plan_destroy(&plan);
    (void)fixed_sig;
    return rc;
}

int weft_bridge_vaargs_call_direct(const void *entry,
                                   const char *fixed_signature,
                                   const weft_sig_parsed *fixed_sig,
                                   const weft_reg_entry *meta,
                                   const weft_bridge_frame *in,
                                   weft_bridge_frame *out, char *errbuf,
                                   size_t errlen)
{
    weft_bridge_frame local_in;
    int has_a_tail;
    int is_va;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (entry == NULL || fixed_signature == NULL || fixed_sig == NULL ||
        in == NULL || out == NULL) {
        set_error(errbuf, errlen,
                  "vaargs: NULL entry/signature/frame");
        return WEFT_ERR_INVALID;
    }
    if (meta != NULL && !weft_registry_entry_is_valid(meta)) {
        set_error(errbuf, errlen, "vaargs: hostfunc entry is tombstoned");
        return WEFT_ERR_NOT_FOUND;
    }
    local_in = *in;
    has_a_tail = !fixed_sig->is_variadic && fixed_sig->arg_count > 0 &&
                 fixed_sig->args[fixed_sig->arg_count - 1].kind ==
                     WEFT_SIG_VA_LIST;
    is_va = fixed_sig->is_variadic || has_a_tail;

    if (!is_va) {
        return weft_bridge_call_direct(entry, fixed_sig, meta, &local_in, out,
                                       errbuf, errlen);
    }
    if (meta == NULL) {
        set_error(errbuf, errlen,
                  "vaargs: variadic signature requires registry metadata");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (meta->callback_mode == WEFT_REG_CALLBACK_SIGNATURE ||
        meta->callback_mode == WEFT_REG_CALLBACK_ARG)
        return handle_callback_fields(entry, meta, fixed_signature, fixed_sig,
                                      &local_in, out, errbuf, errlen);
    if (meta->vaargs_policy != WEFT_VAARGS_NONE)
        return handle_policy(entry, meta, fixed_signature, fixed_sig, &local_in, out,
                             errbuf, errlen);
    set_error(errbuf, errlen,
              "vaargs: variadic signature has no callback or vaargs policy");
    return WEFT_ERR_UNSUPPORTED;
}

int weft_bridge_vaargs_call_entry(const weft_reg_entry *entry,
                                  const weft_bridge_frame *in,
                                  weft_bridge_frame *out, char *errbuf,
                                  size_t errlen)
{
    const void *fn;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (entry == NULL || in == NULL || out == NULL) {
        set_error(errbuf, errlen, "vaargs: NULL entry or frame");
        return WEFT_ERR_INVALID;
    }
    if (!weft_registry_entry_is_valid(entry)) {
        set_error(errbuf, errlen,
                  "vaargs: hostfunc entry '%s' is tombstoned/unregistered",
                  entry->name != NULL ? entry->name : "(unknown)");
        return WEFT_ERR_NOT_FOUND;
    }
    if (entry->kind != WEFT_REG_KIND_FUNC) {
        set_error(errbuf, errlen,
                  "vaargs: hostdata entry '%s' is not callable",
                  entry->name != NULL ? entry->name : "(unknown)");
        return WEFT_ERR_CONFLICT;
    }
    if (entry->parsed == NULL || entry->signature == NULL) {
        set_error(errbuf, errlen,
                  "vaargs: hostfunc entry '%s' has no parsed signature",
                  entry->name != NULL ? entry->name : "(unknown)");
        return WEFT_ERR_INVALID;
    }
    fn = entry->host_entry != NULL ? entry->host_entry : entry->entry;
    return weft_bridge_vaargs_call_direct(fn, entry->signature, entry->parsed,
                                          entry, in, out, errbuf, errlen);
}

int weft_bridge_vaargs_dispatch_frame(weft_registry *reg, uint32_t token,
                                      const weft_bridge_frame *in,
                                      weft_bridge_frame *out, char *errbuf,
                                      size_t errlen)
{
    const weft_reg_entry *entry = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (reg == NULL || in == NULL || out == NULL) {
        set_error(errbuf, errlen, "vaargs: NULL registry or frame");
        return WEFT_ERR_INVALID;
    }
    if (token == 0) {
        set_error(errbuf, errlen, "vaargs: token 0 is not a valid token");
        return WEFT_ERR_INVALID;
    }
    rc = weft_registry_find_by_token_acquire(reg, token, &entry);
    if (rc != WEFT_OK || entry == NULL) {
        set_error(errbuf, errlen, "vaargs: unknown hostfunc token %u",
                  (unsigned)token);
        return WEFT_ERR_NOT_FOUND;
    }
    rc = weft_bridge_vaargs_call_entry(entry, in, out, errbuf, errlen);
    weft_registry_entry_release(entry);
    return rc;
}

int weft_bridge_vaargs_dispatch(weft_registry *reg, uint32_t token,
                                const weft_guest_regs *guest_regs,
                                weft_guest_regs *out_regs, char *errbuf,
                                size_t errlen)
{
    weft_bridge_frame in_frame, out_frame;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (reg == NULL || guest_regs == NULL) {
        set_error(errbuf, errlen, "vaargs: NULL registry or guest regs");
        return WEFT_ERR_INVALID;
    }
    memset(&in_frame, 0, sizeof(in_frame));
    in_frame.regs = *guest_regs;
    memset(&out_frame, 0, sizeof(out_frame));
    rc = weft_bridge_vaargs_dispatch_frame(reg, token, &in_frame, &out_frame,
                                           errbuf, errlen);
    if (rc == WEFT_OK && out_regs != NULL)
        *out_regs = out_frame.regs;
    return rc;
}
