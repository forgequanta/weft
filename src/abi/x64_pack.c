/* x86_64 SysV register/stack argument packing and return unpacking (3.3). */
#include "abi/classify.h"

#include <stdarg.h>
#include <stdio.h>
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

static int align_up(size_t value, size_t align, size_t *out)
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
    for (i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

static void write_le_upto(unsigned char *dst, uint64_t v, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        dst[i] = (unsigned char)((v >> (8u * i)) & 0xFFu);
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

static uint64_t width_mask(unsigned bits)
{
    if (bits == 0)
        return 0;
    if (bits >= 64)
        return UINT64_MAX;
    return ((uint64_t)1 << bits) - 1u;
}

/* Argument normalization matching x86_64 compilers: sub-32-bit signed values
 * are sign-extended to 32 bits (upper 32 zero due to 32-bit register writes);
 * unsigned values are zero-extended to 32 bits; 64-bit values pass through. */
static uint64_t normalize_arg_int(weft_sig_kind kind, uint64_t raw)
{
    size_t bytes = int_kind_bytes(kind);
    unsigned bits;
    uint64_t mask, v;

    if (bytes == 0)
        return raw;
    bits = (unsigned)(bytes * 8u);
    mask = width_mask(bits);
    v = raw & mask;
    if (int_kind_is_signed(kind) && bits < 64) {
        if (v & ((uint64_t)1 << (bits - 1u)))
            v |= ~mask;
    }
    if (bits <= 32)
        v &= 0xFFFFFFFFULL;
    return v;
}

/* Return normalization: signed small integers sign-extend to 64 bits,
 * unsigned zero-extend; 64-bit values keep all bits. */
static uint64_t normalize_return_int(weft_sig_kind kind, uint64_t raw)
{
    size_t bytes = int_kind_bytes(kind);
    unsigned bits;
    uint64_t mask, v;

    if (bytes == 0)
        return raw;
    bits = (unsigned)(bytes * 8u);
    mask = width_mask(bits);
    v = raw & mask;
    if (int_kind_is_signed(kind) && bits < 64) {
        if (v & ((uint64_t)1 << (bits - 1u)))
            v |= ~mask;
    }
    return v;
}

static int is_integer_kind(weft_sig_kind kind)
{
    return int_kind_bytes(kind) != 0;
}

static int stack_push(weft_x64_call_frame *frame, size_t *cursor,
                      size_t align, const void *src, size_t len,
                      char *errbuf, size_t errlen)
{
    size_t slot_align, offset, slot;

    if (len == 0)
        return WEFT_OK;
    slot_align = align < 8 ? 8 : (align > 16 ? 16 : align);
    if (align_up(*cursor, slot_align, &offset) != 0 ||
        align_up(len, 8, &slot) != 0 ||
        offset > SIZE_MAX - slot) {
        set_error(errbuf, errlen, "x64_pack: stack offset overflow");
        return WEFT_ERR_INVALID;
    }
    if (offset + slot > frame->stack_size || frame->stack == NULL) {
        set_error(errbuf, errlen,
                  "x64_pack: stack buffer too small (need %zu, have %zu)",
                  offset + slot, frame->stack_size);
        return WEFT_ERR_INVALID;
    }
    memset(frame->stack + offset, 0, slot);
    if (src != NULL)
        memcpy(frame->stack + offset, src, len);
    *cursor = offset + slot;
    return WEFT_OK;
}

static int pack_scalar_on_stack(weft_x64_call_frame *frame, size_t *cursor,
                                const weft_sig_type *type,
                                const weft_x64_type_class *cls,
                                const weft_abi_value *val,
                                char *errbuf, size_t errlen)
{
    unsigned char sb[8];
    uint64_t v;

    memset(sb, 0, sizeof(sb));
    if (is_integer_kind(type->kind)) {
        v = normalize_arg_int(type->kind, val->u64);
        write_le_upto(sb, v, cls->size);
    } else if (type->kind == WEFT_SIG_F32) {
        write_le_upto(sb, val->u64 & 0xFFFFFFFFULL, 4);
    } else if (type->kind == WEFT_SIG_F64) {
        write_le_upto(sb, val->u64, 8);
    } else {
        set_error(errbuf, errlen, "x64_pack: internal scalar stack error");
        return WEFT_ERR_INVALID;
    }
    return stack_push(frame, cursor, cls->align, sb, cls->size,
                      errbuf, errlen);
}

int weft_x64_pack_call(const weft_sig_parsed *sig,
                       const weft_abi_value *args,
                       void *sret_buf, size_t sret_size,
                       weft_x64_call_frame *frame,
                       char *errbuf, size_t errlen)
{
    weft_x64_type_class ret_class;
    unsigned char *saved_stack;
    size_t saved_stack_size;
    size_t int_used = 0;
    size_t sse_used = 0;
    size_t cursor = 0;
    size_t i;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (sig == NULL || frame == NULL) {
        set_error(errbuf, errlen, "x64_pack: NULL signature or frame");
        return WEFT_ERR_INVALID;
    }
    if (sig->arg_count > 0 && args == NULL) {
        set_error(errbuf, errlen, "x64_pack: NULL args array");
        return WEFT_ERR_INVALID;
    }

    saved_stack = frame->stack;
    saved_stack_size = frame->stack_size;
    memset(frame, 0, sizeof(*frame));
    frame->stack = saved_stack;
    frame->stack_size = saved_stack_size;
    if (frame->stack != NULL && frame->stack_size > 0)
        memset(frame->stack, 0, frame->stack_size);

    rc = weft_x64_classify_type(&sig->ret, &ret_class, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (ret_class.is_memory) {
        if (sret_buf == NULL || sret_size < ret_class.size) {
            set_error(errbuf, errlen,
                      "x64_pack: MEMORY return needs sret buffer of %zu bytes",
                      ret_class.size);
            return WEFT_ERR_INVALID;
        }
        frame->sret = sret_buf;
        frame->sret_size = sret_size;
        frame->sret_used = 1;
        frame->iregs[0] = (uint64_t)(uintptr_t)sret_buf;
        int_used = 1;
    }

    for (i = 0; i < sig->arg_count; i++) {
        const weft_sig_type *type = &sig->args[i];
        const weft_abi_value *val = &args[i];
        weft_x64_type_class cls;
        size_t need_int = 0, need_sse = 0;
        int j;

        rc = weft_x64_classify_type(type, &cls, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        if (cls.is_void)
            continue;
        if (cls.size == 0)
            continue; /* empty aggregate consumes no storage */

        if (type->kind == WEFT_SIG_LONG_DOUBLE) {
            if (val->kind != WEFT_ABI_VALUE_LONG_DOUBLE) {
                set_error(errbuf, errlen,
                          "x64_pack: arg %zu expects LONG_DOUBLE value", i);
                return WEFT_ERR_INVALID;
            }
            rc = stack_push(frame, &cursor, cls.align, val->bytes, 16,
                            errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            continue;
        }

        /* C parameter adjustment: va_list is an array type, so a function
         * parameter declared as va_list receives a pointer to the va_list
         * object (one INTEGER register / 8-byte stack slot). */
        if (type->kind == WEFT_SIG_VA_LIST) {
            if (val->kind != WEFT_ABI_VALUE_INT) {
                set_error(errbuf, errlen,
                          "x64_pack: va_list arg %zu expects INT pointer value",
                          i);
                return WEFT_ERR_INVALID;
            }
            if (int_used < 6) {
                frame->iregs[int_used++] = val->u64;
            } else {
                unsigned char sb[8];
                memset(sb, 0, sizeof(sb));
                write_le_upto(sb, val->u64, 8);
                rc = stack_push(frame, &cursor, 8, sb, 8, errbuf, errlen);
                if (rc != WEFT_OK)
                    return rc;
            }
            continue;
        }

        if (weft_x64_class_passed_in_memory(&cls)) {
            if (val->kind != WEFT_ABI_VALUE_MEMORY) {
                set_error(errbuf, errlen,
                          "x64_pack: arg %zu expects MEMORY aggregate value",
                          i);
                return WEFT_ERR_INVALID;
            }
            if (val->ptr == NULL || val->size < cls.size) {
                set_error(errbuf, errlen,
                          "x64_pack: arg %zu aggregate buffer too small", i);
                return WEFT_ERR_INVALID;
            }
            rc = stack_push(frame, &cursor, cls.align, val->ptr, cls.size,
                            errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            continue;
        }

        /* Validate value kind and count required registers. */
        if (is_integer_kind(type->kind)) {
            if (val->kind != WEFT_ABI_VALUE_INT) {
                set_error(errbuf, errlen,
                          "x64_pack: arg %zu expects INT value", i);
                return WEFT_ERR_INVALID;
            }
        } else if (type->kind == WEFT_SIG_F32) {
            if (val->kind != WEFT_ABI_VALUE_F32) {
                set_error(errbuf, errlen,
                          "x64_pack: arg %zu expects F32 value", i);
                return WEFT_ERR_INVALID;
            }
        } else if (type->kind == WEFT_SIG_F64) {
            if (val->kind != WEFT_ABI_VALUE_F64) {
                set_error(errbuf, errlen,
                          "x64_pack: arg %zu expects F64 value", i);
                return WEFT_ERR_INVALID;
            }
        } else {
            /* Register-classified aggregate. */
            if (val->kind != WEFT_ABI_VALUE_MEMORY) {
                set_error(errbuf, errlen,
                          "x64_pack: arg %zu expects MEMORY aggregate value",
                          i);
                return WEFT_ERR_INVALID;
            }
            if (cls.size > 16 || (val->ptr == NULL && cls.size > 0) ||
                val->size < cls.size) {
                set_error(errbuf, errlen,
                          "x64_pack: arg %zu invalid aggregate buffer", i);
                return WEFT_ERR_INVALID;
            }
        }

        for (j = 0; j < cls.num_eightbytes && j < 2; j++) {
            if (cls.cls[j] == WEFT_X64_CLASS_INTEGER)
                need_int++;
            else if (cls.cls[j] == WEFT_X64_CLASS_SSE)
                need_sse++;
        }

        if (int_used + need_int > 6 || sse_used + need_sse > 8) {
            /* Whole argument goes to the stack; no partial register use. */
            if (is_integer_kind(type->kind) ||
                type->kind == WEFT_SIG_F32 ||
                type->kind == WEFT_SIG_F64) {
                rc = pack_scalar_on_stack(frame, &cursor, type, &cls, val,
                                          errbuf, errlen);
            } else {
                rc = stack_push(frame, &cursor, cls.align, val->ptr, cls.size,
                                errbuf, errlen);
            }
            if (rc != WEFT_OK)
                return rc;
            continue;
        }

        if (is_integer_kind(type->kind)) {
            frame->iregs[int_used++] =
                normalize_arg_int(type->kind, val->u64);
        } else if (type->kind == WEFT_SIG_F32) {
            frame->xmm[sse_used][0] = val->u64 & 0xFFFFFFFFULL;
            frame->xmm[sse_used][1] = 0;
            sse_used++;
        } else if (type->kind == WEFT_SIG_F64) {
            frame->xmm[sse_used][0] = val->u64;
            frame->xmm[sse_used][1] = 0;
            sse_used++;
        } else {
            unsigned char tmp[16];
            memset(tmp, 0, sizeof(tmp));
            if (cls.size > 0)
                memcpy(tmp, val->ptr, cls.size);
            for (j = 0; j < cls.num_eightbytes && j < 2; j++) {
                uint64_t eight = read_le64(tmp + (size_t)j * 8u);
                if (cls.cls[j] == WEFT_X64_CLASS_INTEGER) {
                    frame->iregs[int_used++] = eight;
                } else if (cls.cls[j] == WEFT_X64_CLASS_SSE) {
                    frame->xmm[sse_used][0] = eight;
                    frame->xmm[sse_used][1] = 0;
                    sse_used++;
                }
            }
        }
    }

    frame->sse_regs_used = (unsigned int)sse_used;
    frame->stack_used = cursor;
    /* SysV requires AL to hold the number of SSE registers used for calls to
     * variadic functions. Concrete signatures used to call variadic guest
     * functions do not carry a 'V' marker, so set AL for every call; callees
     * that are not variadic ignore it. */
    frame->rax = (uint64_t)(sse_used & 0xFFu);
    return WEFT_OK;
}

int weft_x64_unpack_return(const weft_sig_type *ret_type,
                           const weft_x64_call_frame *frame,
                           weft_abi_value *out,
                           char *errbuf, size_t errlen)
{
    weft_x64_type_class cls;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (ret_type == NULL || frame == NULL || out == NULL) {
        set_error(errbuf, errlen, "x64_unpack: NULL argument");
        return WEFT_ERR_INVALID;
    }
    rc = weft_x64_classify_type(ret_type, &cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (ret_type->kind == WEFT_SIG_VOID || cls.is_void) {
        out->kind = WEFT_ABI_VALUE_VOID;
        return WEFT_OK;
    }
    if (cls.size == 0) {
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = 0;
        out->ptr = NULL;
        return WEFT_OK;
    }

    if (is_integer_kind(ret_type->kind)) {
        out->kind = WEFT_ABI_VALUE_INT;
        out->u64 = normalize_return_int(ret_type->kind, frame->rax);
        return WEFT_OK;
    }
    if (ret_type->kind == WEFT_SIG_F32) {
        out->kind = WEFT_ABI_VALUE_F32;
        out->u64 = frame->xmm_ret[0][0] & 0xFFFFFFFFULL;
        return WEFT_OK;
    }
    if (ret_type->kind == WEFT_SIG_F64) {
        out->kind = WEFT_ABI_VALUE_F64;
        out->u64 = frame->xmm_ret[0][0];
        return WEFT_OK;
    }
    if (ret_type->kind == WEFT_SIG_LONG_DOUBLE) {
        out->kind = WEFT_ABI_VALUE_LONG_DOUBLE;
        memcpy(out->bytes, frame->x87_ret, 16);
        return WEFT_OK;
    }

    if (cls.is_memory) {
        if (frame->sret == NULL || !frame->sret_used) {
            set_error(errbuf, errlen,
                      "x64_unpack: MEMORY return has no sret buffer");
            return WEFT_ERR_INVALID;
        }
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = cls.size;
        out->ptr = frame->sret;
        return WEFT_OK;
    }

    /* Aggregate containing x87 long double (e.g. H{D}). */
    if (cls.cls[0] == WEFT_X64_CLASS_X87 &&
        cls.cls[1] == WEFT_X64_CLASS_X87UP) {
        size_t n = cls.size < 16 ? cls.size : 16;
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = cls.size;
        memcpy(out->bytes, frame->x87_ret, n);
        return WEFT_OK;
    }

    /* Register-returned aggregate. */
    {
        unsigned char tmp[16];
        int next_int = 0;
        int next_sse = 0;
        int j, b;
        size_t n;

        memset(tmp, 0, sizeof(tmp));
        for (j = 0; j < cls.num_eightbytes && j < 2; j++) {
            uint64_t eight = 0;
            weft_x64_class c = cls.cls[j];
            if (c == WEFT_X64_CLASS_NO_CLASS)
                continue;
            if (c == WEFT_X64_CLASS_INTEGER) {
                if (next_int == 0)
                    eight = frame->rax;
                else if (next_int == 1)
                    eight = frame->rdx;
                else {
                    set_error(errbuf, errlen,
                              "x64_unpack: too many INTEGER return eightbytes");
                    return WEFT_ERR_UNSUPPORTED;
                }
                next_int++;
            } else if (c == WEFT_X64_CLASS_SSE) {
                if (next_sse == 0)
                    eight = frame->xmm_ret[0][0];
                else if (next_sse == 1)
                    eight = frame->xmm_ret[1][0];
                else {
                    set_error(errbuf, errlen,
                              "x64_unpack: too many SSE return eightbytes");
                    return WEFT_ERR_UNSUPPORTED;
                }
                next_sse++;
            } else {
                set_error(errbuf, errlen,
                          "x64_unpack: unsupported aggregate return class %s",
                          weft_x64_class_name(c));
                return WEFT_ERR_UNSUPPORTED;
            }
            for (b = 0; b < 8; b++)
                tmp[j * 8 + b] =
                    (unsigned char)((eight >> (8 * b)) & 0xFFu);
        }
        n = cls.size < 16 ? cls.size : 16;
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = cls.size;
        out->ptr = NULL;
        memcpy(out->bytes, tmp, n);
        return WEFT_OK;
    }
}

size_t weft_x64_stack_alloc_size(const weft_x64_call_frame *frame)
{
    size_t out;
    if (frame == NULL)
        return 0;
    if (align_up(frame->stack_used, 16, &out) != 0)
        return frame->stack_used;
    return out;
}
