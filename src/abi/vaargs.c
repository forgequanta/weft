/* x86_64 SysV va_list traversal, default promotions and runtime hostfunc
 * variadic model (task 3.5). Pure/thread-safe, no global state, no abort. */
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

static uint64_t read_le64(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
}

static uint32_t read_le32(const unsigned char *p)
{
    uint32_t v = 0;
    int i;
    for (i = 3; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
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

static uint64_t normalize_int_value(weft_sig_kind kind, uint64_t raw)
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

/* ---- default promotions / runtime signature ---- */

int weft_va_promote_type(const weft_sig_type *in, weft_sig_type *out,
                         char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (in == NULL || out == NULL) {
        set_error(errbuf, errlen, "va_promote_type: NULL argument");
        return WEFT_ERR_INVALID;
    }
    switch (in->kind) {
    case WEFT_SIG_F32:
        *out = *in;
        out->kind = WEFT_SIG_F64;
        return WEFT_OK;
    case WEFT_SIG_U8:
    case WEFT_SIG_I8:
    case WEFT_SIG_U16:
    case WEFT_SIG_I16:
        *out = *in;
        out->kind = WEFT_SIG_I32;
        return WEFT_OK;
    case WEFT_SIG_VAARGS:
    case WEFT_SIG_VA_LIST:
    case WEFT_SIG_VOID:
        set_error(errbuf, errlen,
                  "va_promote_type: '%s' cannot be a variadic argument",
                  weft_sig_kind_name(in->kind));
        return WEFT_ERR_UNSUPPORTED;
    default:
        *out = *in;
        return WEFT_OK;
    }
}

int weft_va_promote_value(const weft_sig_type *raw_type,
                          const weft_abi_value *in,
                          weft_sig_type *promoted_type,
                          weft_abi_value *out,
                          char *errbuf, size_t errlen)
{
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (raw_type == NULL || in == NULL || promoted_type == NULL ||
        out == NULL) {
        set_error(errbuf, errlen, "va_promote_value: NULL argument");
        return WEFT_ERR_INVALID;
    }
    rc = weft_va_promote_type(raw_type, promoted_type, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (raw_type->kind == WEFT_SIG_F32) {
        float f;
        double d;
        uint32_t bits;
        if (in->kind != WEFT_ABI_VALUE_F32) {
            set_error(errbuf, errlen,
                      "va_promote_value: F32 requires F32 value");
            return WEFT_ERR_INVALID;
        }
        bits = (uint32_t)in->u64;
        memcpy(&f, &bits, sizeof(f));
        d = (double)f;
        memset(out, 0, sizeof(*out));
        out->kind = WEFT_ABI_VALUE_F64;
        memcpy(&out->u64, &d, sizeof(d));
        return WEFT_OK;
    }
    if (raw_type->kind == WEFT_SIG_U8 || raw_type->kind == WEFT_SIG_I8 ||
        raw_type->kind == WEFT_SIG_U16 || raw_type->kind == WEFT_SIG_I16) {
        if (in->kind != WEFT_ABI_VALUE_INT) {
            set_error(errbuf, errlen,
                      "va_promote_value: small int requires INT value");
            return WEFT_ERR_INVALID;
        }
        memset(out, 0, sizeof(*out));
        out->kind = WEFT_ABI_VALUE_INT;
        out->u64 = normalize_int_value(raw_type->kind, in->u64);
        return WEFT_OK;
    }
    *out = *in;
    return WEFT_OK;
}

int weft_va_parse_runtime_signature(const char *runtime_sig,
                                    weft_sig_parsed **out,
                                    char *errbuf, size_t errlen)
{
    weft_sig_parsed *parsed = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (runtime_sig == NULL || out == NULL) {
        set_error(errbuf, errlen,
                  "va_parse_runtime_signature: NULL argument");
        return WEFT_ERR_INVALID;
    }
    rc = weft_sig_parse(runtime_sig, &parsed, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (parsed->is_variadic) {
        set_error(errbuf, errlen,
                  "runtime signature must not contain trailing V: %s",
                  runtime_sig);
        weft_sig_free(parsed);
        return WEFT_ERR_SIGNATURE;
    }
    *out = parsed;
    return WEFT_OK;
}

/* ---- x86_64 va_list ---- */

static int va_offsets_valid(uint32_t gp_offset, uint32_t fp_offset)
{
    if (gp_offset > WEFT_X64_VA_GP_MAX * 8u || (gp_offset % 8u) != 0)
        return 0;
    if (fp_offset < WEFT_X64_VA_FP_SAVE_OFFSET ||
        fp_offset > WEFT_X64_VA_REG_SAVE_SIZE)
        return 0;
    if (((fp_offset - WEFT_X64_VA_FP_SAVE_OFFSET) % 16u) != 0)
        return 0;
    return 1;
}

int weft_va_list_x64_init(weft_va_list_x64 *ap,
                          void *reg_save_area,
                          uint32_t gp_offset,
                          uint32_t fp_offset,
                          void *overflow_arg_area,
                          char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (ap == NULL || reg_save_area == NULL || overflow_arg_area == NULL) {
        set_error(errbuf, errlen, "va_list_init: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (!va_offsets_valid(gp_offset, fp_offset)) {
        set_error(errbuf, errlen,
                  "va_list_init: invalid offsets gp=%u fp=%u",
                  gp_offset, fp_offset);
        return WEFT_ERR_INVALID;
    }
    ap->gp_offset = gp_offset;
    ap->fp_offset = fp_offset;
    ap->reg_save_area = reg_save_area;
    ap->overflow_arg_area = overflow_arg_area;
    return WEFT_OK;
}

int weft_va_list_x64_copy(const weft_va_list_x64 *src,
                          weft_va_list_x64 *dst,
                          char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (src == NULL || dst == NULL) {
        set_error(errbuf, errlen, "va_list_copy: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (!va_offsets_valid(src->gp_offset, src->fp_offset) ||
        src->reg_save_area == NULL || src->overflow_arg_area == NULL) {
        set_error(errbuf, errlen, "va_list_copy: invalid source va_list");
        return WEFT_ERR_INVALID;
    }
    *dst = *src;
    return WEFT_OK;
}

static int align_overflow(weft_va_list_x64 *ap, size_t align,
                          unsigned char **out, char *errbuf, size_t errlen)
{
    uintptr_t p = (uintptr_t)ap->overflow_arg_area;
    size_t pad;

    if (p == 0) {
        set_error(errbuf, errlen, "va_arg: NULL overflow_arg_area");
        return WEFT_ERR_INVALID;
    }
    if (align < 8)
        align = 8;
    if (align > 16)
        align = 16;
    pad = (size_t)((align - (p % align)) % align);
    if (p > UINTPTR_MAX - pad) {
        set_error(errbuf, errlen, "va_arg: overflow pointer overflow");
        return WEFT_ERR_INVALID;
    }
    p += pad;
    ap->overflow_arg_area = (void *)p;
    *out = (unsigned char *)p;
    return WEFT_OK;
}

static int advance_overflow(weft_va_list_x64 *ap, size_t bytes,
                            char *errbuf, size_t errlen)
{
    uintptr_t p = (uintptr_t)ap->overflow_arg_area;
    if (p > UINTPTR_MAX - bytes) {
        set_error(errbuf, errlen, "va_arg: overflow pointer overflow");
        return WEFT_ERR_INVALID;
    }
    ap->overflow_arg_area = (void *)(p + bytes);
    return WEFT_OK;
}

static int read_overflow_scalar(weft_va_list_x64 *ap, size_t bytes,
                                unsigned char *dst, char *errbuf,
                                size_t errlen)
{
    unsigned char *p = NULL;
    int rc = align_overflow(ap, 8, &p, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    memcpy(dst, p, bytes);
    return advance_overflow(ap, 8, errbuf, errlen);
}

static int read_overflow_memory(weft_va_list_x64 *ap,
                                const weft_x64_type_class *cls,
                                weft_abi_value *out,
                                char *errbuf, size_t errlen)
{
    unsigned char *p = NULL;
    size_t size = cls->size;
    size_t slot;
    int rc = align_overflow(ap, cls->align, &p, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    memset(out, 0, sizeof(*out));
    out->kind = WEFT_ABI_VALUE_MEMORY;
    out->size = size;
    if (size == 0) {
        out->ptr = NULL;
        return WEFT_OK;
    }
    if (size <= 16) {
        memcpy(out->bytes, p, size);
        out->ptr = NULL;
    } else {
        out->ptr = p;
        memcpy(out->bytes, p, 16);
    }
    if (align_up_size(size, 8, &slot) != 0) {
        set_error(errbuf, errlen, "va_arg: struct size overflow");
        return WEFT_ERR_INVALID;
    }
    return advance_overflow(ap, slot, errbuf, errlen);
}

int weft_va_list_x64_arg(weft_va_list_x64 *ap,
                         const weft_sig_type *type,
                         weft_abi_value *out,
                         char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (ap == NULL || type == NULL || out == NULL) {
        set_error(errbuf, errlen, "va_arg: NULL argument");
        return WEFT_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    if (!va_offsets_valid(ap->gp_offset, ap->fp_offset) ||
        ap->reg_save_area == NULL || ap->overflow_arg_area == NULL) {
        set_error(errbuf, errlen, "va_arg: corrupted va_list");
        return WEFT_ERR_INVALID;
    }
    if (type->array_count == 0) {
        set_error(errbuf, errlen, "va_arg: array_count must be positive");
        return WEFT_ERR_INVALID;
    }
    if (type->kind == WEFT_SIG_VAARGS || type->kind == WEFT_SIG_VA_LIST) {
        set_error(errbuf, errlen,
                  "va_arg: unsupported type '%s'",
                  weft_sig_kind_name(type->kind));
        return WEFT_ERR_UNSUPPORTED;
    }
    if (type->kind == WEFT_SIG_VOID) {
        set_error(errbuf, errlen, "va_arg: void is not a value type");
        return WEFT_ERR_UNSUPPORTED;
    }

    if (type->array_count == 1 && is_scalar_int_kind(type->kind)) {
        unsigned char slot[8];
        unsigned char *p;
        if (ap->gp_offset + 8u <= WEFT_X64_VA_GP_MAX * 8u) {
            p = (unsigned char *)ap->reg_save_area + ap->gp_offset;
            ap->gp_offset += 8u;
        } else {
            int rc = read_overflow_scalar(ap, 8, slot, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            p = slot;
        }
        out->kind = WEFT_ABI_VALUE_INT;
        out->u64 = normalize_int_value(type->kind, read_le64(p));
        return WEFT_OK;
    }
    if (type->array_count == 1 &&
        (type->kind == WEFT_SIG_F32 || type->kind == WEFT_SIG_F64)) {
        size_t bytes = type->kind == WEFT_SIG_F32 ? 4u : 8u;
        unsigned char slot[8];
        unsigned char *p;
        if (ap->fp_offset + 16u <= WEFT_X64_VA_REG_SAVE_SIZE) {
            p = (unsigned char *)ap->reg_save_area + ap->fp_offset;
            ap->fp_offset += 16u;
        } else {
            int rc = read_overflow_scalar(ap, bytes, slot, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            p = slot;
        }
        out->kind = type->kind == WEFT_SIG_F32 ? WEFT_ABI_VALUE_F32
                                               : WEFT_ABI_VALUE_F64;
        out->u64 = (type->kind == WEFT_SIG_F32) ? read_le32(p) : read_le64(p);
        return WEFT_OK;
    }
    if (type->array_count == 1 && type->kind == WEFT_SIG_LONG_DOUBLE) {
        unsigned char *p = NULL;
        int rc = align_overflow(ap, 16, &p, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        out->kind = WEFT_ABI_VALUE_LONG_DOUBLE;
        memcpy(out->bytes, p, 16);
        return advance_overflow(ap, 16, errbuf, errlen);
    }

    /* Aggregate / repetition: classify and read register or memory slot. */
    {
        weft_x64_type_class cls;
        int rc = weft_x64_classify_type(type, &cls, errbuf, errlen);
        int i;

        if (rc != WEFT_OK)
            return rc;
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
                          "va_arg: aggregate containing long double is "
                          "unsupported");
                return WEFT_ERR_UNSUPPORTED;
            }
        }
        if (weft_x64_class_passed_in_memory(&cls))
            return read_overflow_memory(ap, &cls, out, errbuf, errlen);

        {
            unsigned need_int = 0, need_sse = 0;
            for (i = 0; i < cls.num_eightbytes && i < 2; ++i) {
                if (cls.cls[i] == WEFT_X64_CLASS_INTEGER)
                    ++need_int;
                else if (cls.cls[i] == WEFT_X64_CLASS_SSE)
                    ++need_sse;
            }
            if (ap->gp_offset + (uint32_t)(need_int * 8u) >
                    WEFT_X64_VA_GP_MAX * 8u ||
                ap->fp_offset + (uint32_t)(need_sse * 16u) >
                    WEFT_X64_VA_REG_SAVE_SIZE) {
                return read_overflow_memory(ap, &cls, out, errbuf, errlen);
            }
            {
                unsigned char tmp[16];
                memset(tmp, 0, sizeof(tmp));
                for (i = 0; i < cls.num_eightbytes && i < 2; ++i) {
                    uint64_t eight;
                    if (cls.cls[i] == WEFT_X64_CLASS_INTEGER) {
                        const unsigned char *p =
                            (const unsigned char *)ap->reg_save_area +
                            ap->gp_offset;
                        eight = read_le64(p);
                        ap->gp_offset += 8u;
                    } else if (cls.cls[i] == WEFT_X64_CLASS_SSE) {
                        const unsigned char *p =
                            (const unsigned char *)ap->reg_save_area +
                            ap->fp_offset;
                        eight = read_le64(p);
                        ap->fp_offset += 16u;
                    } else {
                        continue;
                    }
                    {
                        int b;
                        for (b = 0; b < 8; ++b)
                            tmp[i * 8 + b] =
                                (unsigned char)((eight >> (8 * b)) & 0xFFu);
                    }
                }
                out->kind = WEFT_ABI_VALUE_MEMORY;
                out->size = cls.size;
                out->ptr = NULL;
                memcpy(out->bytes, tmp,
                       cls.size < 16 ? cls.size : 16);
                return WEFT_OK;
            }
        }
    }
}

int weft_va_list_x64_first(const weft_va_list_x64 *ap,
                           const weft_sig_type *type,
                           weft_abi_value *out,
                           char *errbuf, size_t errlen)
{
    weft_va_list_x64 local;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    rc = weft_va_list_x64_copy(ap, &local, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    return weft_va_list_x64_arg(&local, type, out, errbuf, errlen);
}

/* ---- runtime hostfunc model ---- */

static void plan_zero(weft_vaargs_plan *plan)
{
    if (plan != NULL)
        memset(plan, 0, sizeof(*plan));
}

int weft_vaargs_plan_parse(const char *fixed_signature,
                           const char *runtime_signature,
                           int callback_arg_index,
                           weft_vaargs_plan *out,
                           char *errbuf, size_t errlen)
{
    weft_sig_parsed *fixed = NULL;
    weft_sig_parsed *runtime = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        plan_zero(out);
    if (fixed_signature == NULL || runtime_signature == NULL || out == NULL) {
        set_error(errbuf, errlen, "vaargs_plan_parse: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (callback_arg_index < -1) {
        set_error(errbuf, errlen,
                  "vaargs_plan_parse: invalid callback_arg_index %d",
                  callback_arg_index);
        return WEFT_ERR_INVALID;
    }

    rc = weft_sig_parse(fixed_signature, &fixed, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    {
        size_t i;
        int has_a = 0;
        int a_count = 0;
        for (i = 0; i < fixed->arg_count; ++i) {
            if (fixed->args[i].kind == WEFT_SIG_VA_LIST) {
                has_a = 1;
                a_count++;
            }
        }
        if (has_a &&
            (fixed->is_variadic || a_count > 1 || fixed->arg_count == 0 ||
             fixed->args[fixed->arg_count - 1].kind != WEFT_SIG_VA_LIST)) {
            set_error(errbuf, errlen,
                      "vaargs_plan_parse: a single trailing 'A' is only valid as the final argument and cannot be mixed with 'V'");
            weft_sig_free(fixed);
            return WEFT_ERR_SIGNATURE;
        }
    }

    if (!fixed->is_variadic &&
        !(fixed->arg_count > 0 &&
          fixed->args[fixed->arg_count - 1].kind == WEFT_SIG_VA_LIST)) {
        set_error(errbuf, errlen,
                  "vaargs_plan_parse: fixed signature must end in V or A: %s",
                  fixed_signature);
        weft_sig_free(fixed);
        return WEFT_ERR_SIGNATURE;
    }

    rc = weft_va_parse_runtime_signature(runtime_signature, &runtime, errbuf,
                                         errlen);
    if (rc != WEFT_OK) {
        weft_sig_free(fixed);
        return rc;
    }

    {
        weft_vaargs_plan plan;
        plan_zero(&plan);
        plan.fixed = fixed;
        plan.runtime = runtime;
        plan.tail_is_va_list =
            (!fixed->is_variadic && fixed->arg_count > 0 &&
             fixed->args[fixed->arg_count - 1].kind == WEFT_SIG_VA_LIST)
                ? 1
                : 0;
        plan.named_count = fixed->arg_count - (plan.tail_is_va_list ? 1u : 0u);
        plan.frame_fixed_count = fixed->arg_count;
        plan.callback_arg_index = callback_arg_index;
        if (callback_arg_index >= 0) {
            if ((size_t)callback_arg_index >= plan.named_count) {
                set_error(errbuf, errlen,
                          "vaargs_plan_parse: callback_arg_index %d out of "
                          "range [0,%zu)",
                          callback_arg_index, plan.named_count);
                weft_sig_free(fixed);
                weft_sig_free(runtime);
                return WEFT_ERR_SIGNATURE;
            }
            plan.source = WEFT_VAARGS_SOURCE_CALLBACK_ARG;
        } else {
            plan.source = WEFT_VAARGS_SOURCE_CALLBACK;
        }
        *out = plan;
    }
    return WEFT_OK;
}

int weft_vaargs_plan_parse_policy(const char *fixed_signature,
                                  weft_vaargs_policy policy,
                                  char vaargs_type,
                                  int include_terminator,
                                  weft_vaargs_plan *out,
                                  char *errbuf, size_t errlen)
{
    weft_sig_parsed *fixed = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        plan_zero(out);
    if (fixed_signature == NULL || out == NULL) {
        set_error(errbuf, errlen, "vaargs_plan_parse_policy: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (policy != WEFT_VAARGS_NONE &&
        policy != WEFT_VAARGS_NULL_TERMINATED) {
        set_error(errbuf, errlen, "vaargs_plan_parse_policy: unknown policy %d",
                  (int)policy);
        return WEFT_ERR_INVALID;
    }
    rc = weft_sig_parse(fixed_signature, &fixed, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (!fixed->is_variadic) {
        set_error(errbuf, errlen,
                  "vaargs_plan_parse_policy: signature must end in V: %s",
                  fixed_signature);
        weft_sig_free(fixed);
        return WEFT_ERR_SIGNATURE;
    }
    for (size_t ai = 0; ai < fixed->arg_count; ++ai) {
        if (fixed->args[ai].kind == WEFT_SIG_VA_LIST) {
            set_error(errbuf, errlen,
                      "vaargs_plan_parse_policy: 'A' is not valid with a V-tail policy");
            weft_sig_free(fixed);
            return WEFT_ERR_SIGNATURE;
        }
    }
    if (policy == WEFT_VAARGS_NONE) {
        if (vaargs_type != 0 || include_terminator != 0) {
            set_error(errbuf, errlen,
                      "vaargs_plan_parse_policy: policy NONE requires zero vaargs_type/include_terminator");
            weft_sig_free(fixed);
            return WEFT_ERR_INVALID;
        }
    } else if (policy == WEFT_VAARGS_NULL_TERMINATED) {
        if (vaargs_type != 'p') {
            set_error(errbuf, errlen,
                      "vaargs_plan_parse_policy: NULL_TERMINATED only supports "
                      "vaargs_type 'p' (got '%c')",
                      vaargs_type >= 32 && vaargs_type < 127 ? vaargs_type : '?');
            weft_sig_free(fixed);
            return WEFT_ERR_UNSUPPORTED;
        }
        if (include_terminator != 0 && include_terminator != 1) {
            set_error(errbuf, errlen,
                      "vaargs_plan_parse_policy: include_terminator must be 0 or 1");
            weft_sig_free(fixed);
            return WEFT_ERR_INVALID;
        }
    }
    {
        weft_vaargs_plan plan;
        plan_zero(&plan);
        plan.fixed = fixed;
        plan.source = (policy == WEFT_VAARGS_NULL_TERMINATED)
                          ? WEFT_VAARGS_SOURCE_NULL_TERMINATED
                          : WEFT_VAARGS_SOURCE_NONE;
        plan.callback_arg_index = -1;
        plan.policy = policy;
        plan.vaargs_type = vaargs_type;
        plan.include_terminator = include_terminator ? 1 : 0;
        plan.named_count = fixed->arg_count;
        plan.frame_fixed_count = fixed->arg_count;
        plan.tail_is_va_list = 0;
        *out = plan;
    }
    return WEFT_OK;
}

void weft_vaargs_plan_destroy(weft_vaargs_plan *plan)
{
    if (plan == NULL)
        return;
    weft_sig_free(plan->fixed);
    weft_sig_free(plan->runtime);
    memset(plan, 0, sizeof(*plan));
}

int weft_vaargs_plan_callback_arg(const weft_vaargs_plan *plan,
                                  const weft_abi_value *fixed_args,
                                  const weft_abi_value **out_ctx,
                                  char *errbuf, size_t errlen)
{
    size_t idx;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_ctx != NULL)
        *out_ctx = NULL;
    if (plan == NULL || fixed_args == NULL || out_ctx == NULL) {
        set_error(errbuf, errlen, "vaargs_plan_callback_arg: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (plan->source != WEFT_VAARGS_SOURCE_CALLBACK &&
        plan->source != WEFT_VAARGS_SOURCE_CALLBACK_ARG) {
        set_error(errbuf, errlen,
                  "vaargs_plan_callback_arg: plan has no callback context");
        return WEFT_ERR_INVALID;
    }
    if (plan->named_count == 0) {
        set_error(errbuf, errlen,
                  "vaargs_plan_callback_arg: signature has no fixed arg");
        return WEFT_ERR_INVALID;
    }
    if (plan->callback_arg_index >= 0)
        idx = (size_t)plan->callback_arg_index;
    else
        idx = plan->named_count - 1u;
    if (idx >= plan->named_count) {
        set_error(errbuf, errlen,
                  "vaargs_plan_callback_arg: index %zu out of range", idx);
        return WEFT_ERR_INVALID;
    }
    *out_ctx = &fixed_args[idx];
    return WEFT_OK;
}

int weft_vaargs_plan_var_types(const weft_vaargs_plan *plan,
                               const weft_sig_type **out_types,
                               size_t *out_count,
                               char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_types != NULL)
        *out_types = NULL;
    if (out_count != NULL)
        *out_count = 0;
    if (plan == NULL || out_types == NULL || out_count == NULL) {
        set_error(errbuf, errlen, "vaargs_plan_var_types: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (plan->source != WEFT_VAARGS_SOURCE_CALLBACK &&
        plan->source != WEFT_VAARGS_SOURCE_CALLBACK_ARG) {
        set_error(errbuf, errlen,
                  "vaargs_plan_var_types: plan has no runtime signature");
        return WEFT_ERR_INVALID;
    }
    if (plan->runtime == NULL) {
        set_error(errbuf, errlen,
                  "vaargs_plan_var_types: missing runtime signature");
        return WEFT_ERR_INVALID;
    }
    *out_types = plan->runtime->args;
    *out_count = plan->runtime->arg_count;
    return WEFT_OK;
}
