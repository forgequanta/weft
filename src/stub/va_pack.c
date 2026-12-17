/* x86_64 SysV variadic call frame / va_list construction and frame decoding
 * for runtime hostfunc models (task 3.5). */
#include "abi/vaargs.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_error(char *errbuf, size_t errlen, const char *fmt, ...)
{
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
}

static int align_up_size(size_t value, size_t align, size_t *out)
{
    size_t rem;

    if (align == 0) {
        *out = value;
        return 0;
    }
    rem = value % align;
    if (rem == 0) {
        *out = value;
        return 0;
    }
    if (value > SIZE_MAX - (align - rem))
        return 1;
    *out = value + align - rem;
    return 0;
}

static size_t stack_slot_align(size_t align)
{
    if (align < 8)
        return 8;
    if (align > 16)
        return 16;
    return align;
}

static size_t int_kind_bytes(weft_sig_kind kind)
{
    switch (kind) {
    case WEFT_SIG_U8:
    case WEFT_SIG_I8:
        return 1;
    case WEFT_SIG_U16:
    case WEFT_SIG_I16:
        return 2;
    case WEFT_SIG_U32:
    case WEFT_SIG_I32:
        return 4;
    case WEFT_SIG_U64:
    case WEFT_SIG_I64:
    case WEFT_SIG_PTR:
        return 8;
    default:
        return 0;
    }
}

static int int_kind_is_signed(weft_sig_kind kind)
{
    return kind == WEFT_SIG_I8 || kind == WEFT_SIG_I16 ||
           kind == WEFT_SIG_I32 || kind == WEFT_SIG_I64;
}

static uint64_t normalize_int(weft_sig_kind kind, uint64_t raw)
{
    size_t bytes = int_kind_bytes(kind);
    unsigned bits;
    uint64_t mask, v;

    if (bytes == 0 || bytes == 8)
        return raw;
    bits = (unsigned)(bytes * 8u);
    mask = ((uint64_t)1 << bits) - 1u;
    v = raw & mask;
    if (int_kind_is_signed(kind) && (v & ((uint64_t)1 << (bits - 1u))))
        v |= ~mask;
    return v;
}

static int is_scalar_int_kind(weft_sig_kind kind)
{
    return int_kind_bytes(kind) != 0;
}

static uint64_t read_le64(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
}

static void write_le(unsigned char *dst, uint64_t v, size_t n)
{
    size_t i;
    for (i = 0; i < n; ++i)
        dst[i] = (unsigned char)((v >> (8u * i)) & 0xFFu);
}

/* ---- combined fixed + promoted vararg signature ---- */

typedef struct va_combined {
    weft_sig_type *types;
    weft_abi_value *values;
    weft_sig_parsed sig;
    int tail_is_va_list;
} va_combined;

static void combined_destroy(va_combined *c)
{
    if (c == NULL)
        return;
    free(c->types);
    free(c->values);
    memset(c, 0, sizeof(*c));
}

static int combined_build(const weft_sig_parsed *fixed_sig,
                          const weft_abi_value *fixed_args,
                          const weft_sig_type *var_types,
                          const weft_abi_value *var_args,
                          size_t var_count,
                          int allow_a_tail,
                          va_combined *out,
                          char *errbuf, size_t errlen)
{
    size_t total, i;
    weft_sig_type *types = NULL;
    weft_abi_value *values = NULL;

    memset(out, 0, sizeof(*out));
    if (fixed_sig == NULL) {
        set_error(errbuf, errlen, "va_pack: NULL fixed signature");
        return WEFT_ERR_INVALID;
    }
    if (fixed_sig->arg_count > 0 && fixed_args == NULL) {
        set_error(errbuf, errlen, "va_pack: NULL fixed args");
        return WEFT_ERR_INVALID;
    }
    if (var_count > 0 && (var_types == NULL || var_args == NULL)) {
        set_error(errbuf, errlen, "va_pack: NULL vararg list");
        return WEFT_ERR_INVALID;
    }

    out->tail_is_va_list =
        (!fixed_sig->is_variadic && fixed_sig->arg_count > 0 &&
         fixed_sig->args[fixed_sig->arg_count - 1].kind == WEFT_SIG_VA_LIST)
            ? 1
            : 0;
    for (i = 0; i < fixed_sig->arg_count; ++i) {
        if (fixed_sig->args[i].kind == WEFT_SIG_VA_LIST &&
            !(out->tail_is_va_list && i + 1 == fixed_sig->arg_count)) {
            set_error(errbuf, errlen,
                      "va_pack: 'A' is only supported as the final arg");
            return WEFT_ERR_SIGNATURE;
        }
    }
    if (out->tail_is_va_list && !allow_a_tail) {
        set_error(errbuf, errlen,
                  "va_pack: signature ending in A is not allowed here");
        return WEFT_ERR_INVALID;
    }
    if (out->tail_is_va_list && var_count > 0) {
        set_error(errbuf, errlen,
                  "va_pack: A tail uses an explicit va_list pointer; "
                  "varargs must be encoded in the va_list");
        return WEFT_ERR_INVALID;
    }
    if (fixed_sig->arg_count > WEFT_SIG_MAX_ARGS ||
        var_count > WEFT_SIG_MAX_ARGS - fixed_sig->arg_count) {
        set_error(errbuf, errlen, "va_pack: too many arguments");
        return WEFT_ERR_SIGNATURE;
    }
    total = fixed_sig->arg_count + var_count;
    if (total > 0) {
        types = (weft_sig_type *)calloc(total, sizeof(*types));
        values = (weft_abi_value *)calloc(total, sizeof(*values));
        if (types == NULL || values == NULL) {
            free(types);
            free(values);
            set_error(errbuf, errlen, "va_pack: out of memory");
            return WEFT_ERR_NOMEM;
        }
    }

    for (i = 0; i < fixed_sig->arg_count; ++i) {
        const weft_sig_type *t = &fixed_sig->args[i];
        if (t->kind == WEFT_SIG_VA_LIST) {
            if (fixed_args[i].kind != WEFT_ABI_VALUE_INT ||
                fixed_args[i].u64 == 0) {
                free(types);
                free(values);
                set_error(errbuf, errlen,
                          "va_pack: A arg %zu expects non-NULL INT pointer",
                          i);
                return WEFT_ERR_INVALID;
            }
            memset(&types[i], 0, sizeof(types[i]));
            types[i].kind = WEFT_SIG_PTR;
            types[i].array_count = 1;
        } else {
            types[i] = *t;
        }
        values[i] = fixed_args[i];
    }
    for (i = 0; i < var_count; ++i) {
        weft_sig_type promoted;
        weft_abi_value promoted_value;
        int rc = weft_va_promote_value(&var_types[i], &var_args[i],
                                       &promoted, &promoted_value,
                                       errbuf, errlen);
        if (rc != WEFT_OK) {
            free(types);
            free(values);
            return rc;
        }
        types[fixed_sig->arg_count + i] = promoted;
        values[fixed_sig->arg_count + i] = promoted_value;
    }

    out->types = types;
    out->values = values;
    out->sig.ret = fixed_sig->ret;
    out->sig.args = types;
    out->sig.arg_count = total;
    out->sig.is_variadic =
        fixed_sig->is_variadic || (var_count > 0 && !out->tail_is_va_list);
    return WEFT_OK;
}

/* Count GP/SSE registers and stack bytes consumed by fixed args (including a
 * hidden sret pointer when ret_is_memory is true), mirroring x64_pack.c. */
static int count_fixed_usage(const weft_sig_parsed *sig, size_t fixed_count,
                             int ret_is_memory,
                             size_t *gp_out, size_t *fp_out,
                             size_t *stack_out,
                             char *errbuf, size_t errlen)
{
    size_t int_used = ret_is_memory ? 1u : 0u;
    size_t sse_used = 0;
    size_t cursor = 0;
    size_t i;

    for (i = 0; i < fixed_count; ++i) {
        const weft_sig_type *t = &sig->args[i];
        weft_x64_type_class cls;
        size_t need_int = 0, need_sse = 0, slot, slot_align;
        int j, rc;

        rc = weft_x64_classify_type(t, &cls, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        if (cls.is_void || cls.size == 0)
            continue;

        if (t->kind == WEFT_SIG_LONG_DOUBLE) {
            slot_align = stack_slot_align(cls.align);
            if (align_up_size(cursor, slot_align, &cursor) != 0 ||
                align_up_size(16, 8, &slot) != 0 ||
                cursor > SIZE_MAX - slot) {
                set_error(errbuf, errlen, "va_pack: stack size overflow");
                return WEFT_ERR_INVALID;
            }
            cursor += slot;
            continue;
        }
        if (weft_x64_class_passed_in_memory(&cls)) {
            slot_align = stack_slot_align(cls.align);
            if (align_up_size(cursor, slot_align, &cursor) != 0 ||
                align_up_size(cls.size, 8, &slot) != 0 ||
                cursor > SIZE_MAX - slot) {
                set_error(errbuf, errlen, "va_pack: stack size overflow");
                return WEFT_ERR_INVALID;
            }
            cursor += slot;
            continue;
        }
        for (j = 0; j < cls.num_eightbytes && j < 2; ++j) {
            if (cls.cls[j] == WEFT_X64_CLASS_INTEGER)
                ++need_int;
            else if (cls.cls[j] == WEFT_X64_CLASS_SSE)
                ++need_sse;
        }
        if (int_used + need_int > WEFT_X64_VA_GP_MAX ||
            sse_used + need_sse > WEFT_X64_VA_FP_MAX) {
            slot_align = stack_slot_align(cls.align);
            if (align_up_size(cursor, slot_align, &cursor) != 0 ||
                align_up_size(cls.size, 8, &slot) != 0 ||
                cursor > SIZE_MAX - slot) {
                set_error(errbuf, errlen, "va_pack: stack size overflow");
                return WEFT_ERR_INVALID;
            }
            cursor += slot;
        } else {
            int_used += need_int;
            sse_used += need_sse;
        }
    }
    *gp_out = int_used;
    *fp_out = sse_used;
    *stack_out = cursor;
    return WEFT_OK;
}

static int estimate_stack_bound(const weft_sig_parsed *sig, size_t *out,
                                char *errbuf, size_t errlen)
{
    size_t cursor = 0;
    size_t i;

    for (i = 0; i < sig->arg_count; ++i) {
        weft_abi_type_info info;
        size_t slot, slot_align;
        int rc = weft_abi_layout_type(&sig->args[i], &info, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        if (info.size == 0)
            continue;
        slot_align = stack_slot_align(info.align);
        if (align_up_size(cursor, slot_align, &cursor) != 0 ||
            align_up_size(info.size, 8, &slot) != 0 ||
            cursor > SIZE_MAX - slot) {
            set_error(errbuf, errlen, "va_pack: stack bound overflow");
            return WEFT_ERR_INVALID;
        }
        cursor += slot;
    }
    if (cursor < 16)
        cursor = 16;
    *out = cursor;
    return WEFT_OK;
}

/* ---- call frame build ---- */

int weft_va_build_call_frame(const weft_sig_parsed *fixed_sig,
                             const weft_abi_value *fixed_args,
                             const weft_sig_type *var_types,
                             const weft_abi_value *var_args,
                             size_t var_count,
                             void *sret_buf, size_t sret_size,
                             weft_x64_call_frame *frame,
                             char *errbuf, size_t errlen)
{
    va_combined c;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (frame == NULL) {
        set_error(errbuf, errlen, "va_build_call_frame: NULL frame");
        return WEFT_ERR_INVALID;
    }
    rc = combined_build(fixed_sig, fixed_args, var_types, var_args,
                        var_count, 1, &c, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    rc = weft_x64_pack_call(&c.sig, c.values, sret_buf, sret_size, frame,
                            errbuf, errlen);
    combined_destroy(&c);
    return rc;
}

/* ---- va_list builder ---- */

int weft_va_list_x64_build(const weft_sig_parsed *fixed_sig,
                           const weft_abi_value *fixed_args,
                           const weft_sig_type *var_types,
                           const weft_abi_value *var_args,
                           size_t var_count,
                           weft_va_list_builder *out_builder,
                           char *errbuf, size_t errlen)
{
    va_combined c;
    weft_x64_call_frame frame;
    weft_x64_type_class ret_cls;
    unsigned char *stack = NULL;
    void *sret = NULL;
    size_t ret_size = 0;
    size_t stack_size = 0;
    size_t gp_used = 0, fp_used = 0, fixed_stack = 0;
    size_t i;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_builder == NULL) {
        set_error(errbuf, errlen, "va_list_build: NULL builder");
        return WEFT_ERR_INVALID;
    }
    memset(out_builder, 0, sizeof(*out_builder));
    rc = combined_build(fixed_sig, fixed_args, var_types, var_args,
                        var_count, 0, &c, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    rc = weft_x64_classify_type(&fixed_sig->ret, &ret_cls, errbuf, errlen);
    if (rc != WEFT_OK)
        goto fail;
    if (ret_cls.is_memory) {
        weft_abi_type_info info;
        rc = weft_abi_layout_type(&fixed_sig->ret, &info, errbuf, errlen);
        if (rc != WEFT_OK)
            goto fail;
        ret_size = info.size > 0 ? info.size : 1;
        sret = calloc(1, ret_size);
        if (sret == NULL) {
            set_error(errbuf, errlen, "va_list_build: out of memory");
            rc = WEFT_ERR_NOMEM;
            goto fail;
        }
    }

    rc = estimate_stack_bound(&c.sig, &stack_size, errbuf, errlen);
    if (rc != WEFT_OK)
        goto fail;
    stack = (unsigned char *)calloc(1, stack_size);
    if (stack == NULL) {
        set_error(errbuf, errlen, "va_list_build: out of memory");
        rc = WEFT_ERR_NOMEM;
        goto fail;
    }

    memset(&frame, 0, sizeof(frame));
    frame.stack = stack;
    frame.stack_size = stack_size;
    rc = weft_x64_pack_call(&c.sig, c.values, sret, ret_size, &frame,
                            errbuf, errlen);
    if (rc != WEFT_OK)
        goto fail;

    rc = count_fixed_usage(&c.sig, fixed_sig->arg_count,
                           ret_cls.is_memory ? 1 : 0,
                           &gp_used, &fp_used, &fixed_stack,
                           errbuf, errlen);
    if (rc != WEFT_OK)
        goto fail;

    memset(out_builder, 0, sizeof(*out_builder));
    memset(out_builder->reg_save_area, 0,
           sizeof(out_builder->reg_save_area));
    for (i = 0; i < WEFT_X64_VA_GP_MAX; ++i)
        write_le(out_builder->reg_save_area + i * 8u, frame.iregs[i], 8);
    for (i = 0; i < WEFT_X64_VA_FP_MAX; ++i) {
        unsigned char *slot = out_builder->reg_save_area +
                              WEFT_X64_VA_FP_SAVE_OFFSET + i * 16u;
        write_le(slot, frame.xmm[i][0], 8);
        write_le(slot + 8, frame.xmm[i][1], 8);
    }
    out_builder->stack = stack;
    out_builder->stack_size = stack_size;
    out_builder->dummy_sret = sret;
    out_builder->list.gp_offset =
        (uint32_t)((gp_used > WEFT_X64_VA_GP_MAX ? WEFT_X64_VA_GP_MAX
                                                 : gp_used) *
                   8u);
    out_builder->list.fp_offset =
        (uint32_t)(WEFT_X64_VA_FP_SAVE_OFFSET +
                   (fp_used > WEFT_X64_VA_FP_MAX ? WEFT_X64_VA_FP_MAX
                                                 : fp_used) *
                       16u);
    out_builder->list.reg_save_area = out_builder->reg_save_area;
    out_builder->list.overflow_arg_area =
        out_builder->stack + (fixed_stack <= stack_size ? fixed_stack : 0);
    combined_destroy(&c);
    return WEFT_OK;

fail:
    free(stack);
    free(sret);
    combined_destroy(&c);
    return rc;
}

void weft_va_list_builder_destroy(weft_va_list_builder *b)
{
    if (b == NULL)
        return;
    free(b->stack);
    free(b->dummy_sret);
    memset(b, 0, sizeof(*b));
}

/* ---- x86_64 call frame reader ---- */

typedef struct va_reader {
    const weft_x64_call_frame *frame;
    unsigned int_reg;
    unsigned fp_reg;
    size_t stack_off;
} va_reader;

static void reader_init(va_reader *r, const weft_x64_call_frame *frame,
                        int skip_sret)
{
    memset(r, 0, sizeof(*r));
    r->frame = frame;
    r->int_reg = skip_sret ? 1u : 0u;
}

static int reader_stack(va_reader *r, size_t align, size_t size,
                        unsigned char **out,
                        char *errbuf, size_t errlen)
{
    size_t offset = r->stack_off;
    size_t slot;
    size_t slot_align = align < 8 ? 8 : (align > 16 ? 16 : align);

    if (align_up_size(offset, slot_align, &offset) != 0 ||
        align_up_size(size, 8, &slot) != 0 ||
        offset > SIZE_MAX - slot) {
        set_error(errbuf, errlen, "va_reader: stack offset overflow");
        return WEFT_ERR_INVALID;
    }
    if (r->frame->stack == NULL || offset + slot > r->frame->stack_size) {
        set_error(errbuf, errlen,
                  "va_reader: stack overflow (need %zu, have %zu)",
                  offset + slot, r->frame->stack_size);
        return WEFT_ERR_INVALID;
    }
    *out = r->frame->stack + offset;
    r->stack_off = offset + slot;
    return WEFT_OK;
}

static int reader_type(va_reader *r, const weft_sig_type *type,
                       weft_abi_value *out,
                       char *errbuf, size_t errlen);

static int reader_aggregate(va_reader *r, const weft_sig_type *type,
                            weft_abi_value *out,
                            char *errbuf, size_t errlen)
{
    weft_x64_type_class cls;
    unsigned char *p = NULL;
    unsigned need_int = 0, need_sse = 0;
    int i, rc;

    rc = weft_x64_classify_type(type, &cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    memset(out, 0, sizeof(*out));
    if (cls.size == 0) {
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = 0;
        out->ptr = NULL;
        return WEFT_OK;
    }
    for (i = 0; i < cls.num_eightbytes && i < 2; ++i) {
        if (cls.cls[i] == WEFT_X64_CLASS_X87 ||
            cls.cls[i] == WEFT_X64_CLASS_X87UP) {
            set_error(errbuf, errlen,
                      "va_reader: aggregate containing long double is "
                      "unsupported");
            return WEFT_ERR_UNSUPPORTED;
        }
    }
    if (!weft_x64_class_passed_in_memory(&cls)) {
        for (i = 0; i < cls.num_eightbytes && i < 2; ++i) {
            if (cls.cls[i] == WEFT_X64_CLASS_INTEGER)
                ++need_int;
            else if (cls.cls[i] == WEFT_X64_CLASS_SSE)
                ++need_sse;
        }
        if (r->int_reg + need_int <= WEFT_X64_VA_GP_MAX &&
            r->fp_reg + need_sse <= WEFT_X64_VA_FP_MAX) {
            unsigned char tmp[16];
            memset(tmp, 0, sizeof(tmp));
            for (i = 0; i < cls.num_eightbytes && i < 2; ++i) {
                uint64_t eight;
                if (cls.cls[i] == WEFT_X64_CLASS_INTEGER) {
                    eight = r->frame->iregs[r->int_reg++];
                } else if (cls.cls[i] == WEFT_X64_CLASS_SSE) {
                    eight = r->frame->xmm[r->fp_reg++][0];
                } else {
                    continue;
                }
                write_le(tmp + i * 8, eight, 8);
            }
            out->kind = WEFT_ABI_VALUE_MEMORY;
            out->size = cls.size;
            out->ptr = NULL;
            memcpy(out->bytes, tmp,
                   cls.size < 16 ? cls.size : 16);
            return WEFT_OK;
        }
    }
    rc = reader_stack(r, cls.align, cls.size, &p, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    out->kind = WEFT_ABI_VALUE_MEMORY;
    out->size = cls.size;
    if (cls.size <= 16) {
        memcpy(out->bytes, p, cls.size);
        out->ptr = NULL;
    } else {
        out->ptr = p;
        memcpy(out->bytes, p, 16);
    }
    return WEFT_OK;
}

static int reader_type(va_reader *r, const weft_sig_type *type,
                       weft_abi_value *out,
                       char *errbuf, size_t errlen)
{
    if (type == NULL) {
        set_error(errbuf, errlen, "va_reader: NULL type");
        return WEFT_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    if (type->array_count == 0) {
        set_error(errbuf, errlen, "va_reader: array_count must be positive");
        return WEFT_ERR_INVALID;
    }
    if (type->kind == WEFT_SIG_VA_LIST) {
        weft_sig_type ptr_type;
        memset(&ptr_type, 0, sizeof(ptr_type));
        ptr_type.kind = WEFT_SIG_PTR;
        ptr_type.array_count = 1;
        return reader_type(r, &ptr_type, out, errbuf, errlen);
    }
    if (type->kind == WEFT_SIG_VOID || type->kind == WEFT_SIG_VAARGS) {
        set_error(errbuf, errlen,
                  "va_reader: unsupported type '%s'",
                  weft_sig_kind_name(type->kind));
        return WEFT_ERR_UNSUPPORTED;
    }

    if (type->array_count == 1 && is_scalar_int_kind(type->kind)) {
        unsigned char *p;
        uint64_t raw;
        if (r->int_reg < WEFT_X64_VA_GP_MAX) {
            raw = r->frame->iregs[r->int_reg++];
        } else {
            int rc = reader_stack(r, 8, 8, &p, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            raw = read_le64(p);
        }
        out->kind = WEFT_ABI_VALUE_INT;
        out->u64 = normalize_int(type->kind, raw);
        return WEFT_OK;
    }
    if (type->array_count == 1 &&
        (type->kind == WEFT_SIG_F32 || type->kind == WEFT_SIG_F64)) {
        uint64_t raw;
        if (r->fp_reg < WEFT_X64_VA_FP_MAX) {
            raw = r->frame->xmm[r->fp_reg++][0];
        } else {
            unsigned char *p;
            int rc = reader_stack(r, 8, 8, &p, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            raw = read_le64(p);
        }
        out->kind = type->kind == WEFT_SIG_F32 ? WEFT_ABI_VALUE_F32
                                               : WEFT_ABI_VALUE_F64;
        out->u64 = type->kind == WEFT_SIG_F32 ? (raw & 0xFFFFFFFFULL) : raw;
        return WEFT_OK;
    }
    if (type->array_count == 1 && type->kind == WEFT_SIG_LONG_DOUBLE) {
        unsigned char *p;
        int rc = reader_stack(r, 16, 16, &p, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        out->kind = WEFT_ABI_VALUE_LONG_DOUBLE;
        memcpy(out->bytes, p, 16);
        return WEFT_OK;
    }
    return reader_aggregate(r, type, out, errbuf, errlen);
}

/* ---- runtime plan / policy decoding ---- */

int weft_vaargs_decode_plan(const weft_vaargs_plan *plan,
                            const weft_x64_call_frame *guest_frame,
                            weft_abi_value *out_args,
                            size_t out_capacity,
                            size_t *out_count,
                            char *errbuf, size_t errlen)
{
    va_reader reader;
    weft_x64_type_class ret_cls;
    size_t total, i;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_count != NULL)
        *out_count = 0;
    if (plan == NULL || guest_frame == NULL || out_count == NULL ||
        (out_capacity > 0 && out_args == NULL)) {
        set_error(errbuf, errlen, "vaargs_decode_plan: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (plan->source != WEFT_VAARGS_SOURCE_CALLBACK &&
        plan->source != WEFT_VAARGS_SOURCE_CALLBACK_ARG) {
        set_error(errbuf, errlen,
                  "vaargs_decode_plan: plan is not a callback model");
        return WEFT_ERR_INVALID;
    }
    if (plan->fixed == NULL || plan->runtime == NULL) {
        set_error(errbuf, errlen, "vaargs_decode_plan: incomplete plan");
        return WEFT_ERR_INVALID;
    }
    total = plan->frame_fixed_count + plan->runtime->arg_count;
    if (out_capacity < total) {
        set_error(errbuf, errlen,
                  "vaargs_decode_plan: output capacity %zu < %zu",
                  out_capacity, total);
        return WEFT_ERR_INVALID;
    }
    rc = weft_x64_classify_type(&plan->fixed->ret, &ret_cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    reader_init(&reader, guest_frame, ret_cls.is_memory ? 1 : 0);

    for (i = 0; i < plan->frame_fixed_count; ++i) {
        rc = reader_type(&reader, &plan->fixed->args[i], &out_args[i],
                         errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
    }

    if (plan->tail_is_va_list) {
        weft_va_list_x64 ap;
        uint64_t ptr = out_args[plan->frame_fixed_count - 1].u64;
        if (out_args[plan->frame_fixed_count - 1].kind != WEFT_ABI_VALUE_INT ||
            ptr == 0) {
            set_error(errbuf, errlen,
                      "vaargs_decode_plan: A argument is not a va_list ptr");
            return WEFT_ERR_INVALID;
        }
        rc = weft_va_list_x64_copy((const weft_va_list_x64 *)(uintptr_t)ptr,
                                   &ap, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        for (i = 0; i < plan->runtime->arg_count; ++i) {
            weft_sig_type promoted;
            rc = weft_va_promote_type(&plan->runtime->args[i], &promoted,
                                      errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            rc = weft_va_list_x64_arg(&ap, &promoted,
                                      &out_args[plan->frame_fixed_count + i],
                                      errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
        }
    } else {
        for (i = 0; i < plan->runtime->arg_count; ++i) {
            weft_sig_type promoted;
            rc = weft_va_promote_type(&plan->runtime->args[i], &promoted,
                                      errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            rc = reader_type(&reader, &promoted,
                             &out_args[plan->frame_fixed_count + i],
                             errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
        }
    }
    *out_count = total;
    return WEFT_OK;
}

int weft_vaargs_apply_policy(const weft_vaargs_plan *plan,
                             const weft_x64_call_frame *guest_frame,
                             weft_abi_value *out_args,
                             size_t out_capacity,
                             size_t *out_count,
                             char *errbuf, size_t errlen)
{
    va_reader reader;
    weft_x64_type_class ret_cls;
    size_t count = 0;
    size_t i;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_count != NULL)
        *out_count = 0;
    if (plan == NULL || guest_frame == NULL || out_count == NULL ||
        (out_capacity > 0 && out_args == NULL)) {
        set_error(errbuf, errlen, "vaargs_apply_policy: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (plan->source != WEFT_VAARGS_SOURCE_NULL_TERMINATED &&
        plan->source != WEFT_VAARGS_SOURCE_NONE) {
        set_error(errbuf, errlen,
                  "vaargs_apply_policy: plan is not a policy model");
        return WEFT_ERR_INVALID;
    }
    if (plan->fixed == NULL) {
        set_error(errbuf, errlen, "vaargs_apply_policy: missing fixed sig");
        return WEFT_ERR_INVALID;
    }
    if (out_capacity < plan->named_count) {
        set_error(errbuf, errlen,
                  "vaargs_apply_policy: output capacity %zu < fixed %zu",
                  out_capacity, plan->named_count);
        return WEFT_ERR_INVALID;
    }
    rc = weft_x64_classify_type(&plan->fixed->ret, &ret_cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    reader_init(&reader, guest_frame, ret_cls.is_memory ? 1 : 0);

    for (i = 0; i < plan->named_count; ++i) {
        rc = reader_type(&reader, &plan->fixed->args[i], &out_args[count],
                         errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        ++count;
    }
    if (plan->source == WEFT_VAARGS_SOURCE_NONE) {
        *out_count = count;
        return WEFT_OK;
    }

    {
        weft_sig_type ptr_type;
        memset(&ptr_type, 0, sizeof(ptr_type));
        ptr_type.kind = WEFT_SIG_PTR;
        ptr_type.array_count = 1;

        for (;;) {
            weft_abi_value val;
            if (count >= out_capacity) {
                set_error(errbuf, errlen,
                          "vaargs_apply_policy: no NULL terminator within "
                          "capacity %zu", out_capacity);
                return WEFT_ERR_INVALID;
            }
            rc = reader_type(&reader, &ptr_type, &val, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            if (val.kind != WEFT_ABI_VALUE_INT) {
                set_error(errbuf, errlen,
                          "vaargs_apply_policy: non-pointer vararg");
                return WEFT_ERR_INVALID;
            }
            if (val.u64 == 0) {
                if (plan->include_terminator)
                    out_args[count++] = val;
                break;
            }
            out_args[count++] = val;
        }
    }
    *out_count = count;
    return WEFT_OK;
}
