/* Generic guest(x86_64) -> host callback dispatcher (task 4.2).
 *
 * Guest register/stack argument unpacking is implemented here because task
 * 3.3 only provides host->guest packing (weft_x64_pack_call). The unpacker
 * mirrors src/abi/x64_pack.c + classify.c rules (GPR/XMM/stack overflow,
 * eightbyte aggregate reconstruction, x87 long double conversion via the
 * abi layout helpers) and then calls the host C function through
 * weft_stub (libffi). Return values are written back using the x86_64 SysV
 * return convention (rax/rdx, xmm0/xmm1, x87 buffer, hidden sret memory).
 */
#include "bridge/weft_bridge.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/vaargs.h"
#include "stub/weft_stub.h"

static void set_error(char *errbuf, size_t errlen, const char *fmt, ...)
{
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
}

/* ---- primitive helpers ---- */

static int is_integer_kind(weft_sig_kind kind)
{
    switch (kind) {
    case WEFT_SIG_U8:
    case WEFT_SIG_I8:
    case WEFT_SIG_U16:
    case WEFT_SIG_I16:
    case WEFT_SIG_U32:
    case WEFT_SIG_I32:
    case WEFT_SIG_U64:
    case WEFT_SIG_I64:
    case WEFT_SIG_PTR:
        return 1;
    default:
        return 0;
    }
}

static int is_signed_kind(weft_sig_kind kind)
{
    return kind == WEFT_SIG_I8 || kind == WEFT_SIG_I16 ||
           kind == WEFT_SIG_I32 || kind == WEFT_SIG_I64;
}

static size_t int_kind_bytes(weft_sig_kind kind)
{
    switch (kind) {
    case WEFT_SIG_U8:
    case WEFT_SIG_I8: return 1;
    case WEFT_SIG_U16:
    case WEFT_SIG_I16: return 2;
    case WEFT_SIG_U32:
    case WEFT_SIG_I32: return 4;
    case WEFT_SIG_U64:
    case WEFT_SIG_I64:
    case WEFT_SIG_PTR: return 8;
    default: return 0;
    }
}

static uint64_t read_le(const unsigned char *p, size_t n)
{
    uint64_t v = 0;
    size_t i;

    if (n > 8)
        n = 8;
    for (i = 0; i < n; i++)
        v |= ((uint64_t)p[i]) << (8u * i);
    return v;
}

static void write_le(unsigned char *p, uint64_t v, size_t n)
{
    size_t i;

    if (n > 8)
        n = 8;
    for (i = 0; i < n; i++)
        p[i] = (unsigned char)((v >> (8u * i)) & 0xFFu);
}

static uint64_t width_mask(unsigned bits)
{
    if (bits == 0)
        return 0;
    if (bits >= 64)
        return UINT64_MAX;
    return ((uint64_t)1 << bits) - 1u;
}

/* Same argument normalization as x64_pack.c: small signed ints sign-extend
 * to 32 bits (upper 32 zero due to x86 32-bit register writes). */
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
    if (is_signed_kind(kind) && bits < 64) {
        if (v & ((uint64_t)1 << (bits - 1u)))
            v |= ~mask;
    }
    if (bits <= 32)
        v &= 0xFFFFFFFFULL;
    return v;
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

/* ---- guest memory access ---- */

static int mem_read_guest(const weft_bridge_mem_ops *mem, uint64_t addr,
                          void *dst, size_t len)
{
    if (len == 0)
        return WEFT_OK;
    if (addr == 0)
        return WEFT_ERR_INVALID;
    if (mem != NULL && mem->read != NULL) {
        if (mem->read(mem->user, addr, dst, len) != 0)
            return WEFT_ERR_IO;
        return WEFT_OK;
    }
    if (addr < 4096)
        return WEFT_ERR_INVALID;
    memcpy(dst, (const void *)(uintptr_t)addr, len);
    return WEFT_OK;
}

static int mem_write_guest(const weft_bridge_mem_ops *mem, uint64_t addr,
                           const void *src, size_t len)
{
    if (len == 0)
        return WEFT_OK;
    if (addr == 0)
        return WEFT_ERR_INVALID;
    if (mem != NULL && mem->write != NULL) {
        if (mem->write(mem->user, addr, src, len) != 0)
            return WEFT_ERR_IO;
        return WEFT_OK;
    }
    if (addr < 4096)
        return WEFT_ERR_INVALID;
    memcpy((void *)(uintptr_t)addr, src, len);
    return WEFT_OK;
}

/* ---- guest argument unpacking ---- */

typedef struct unpack_state {
    uint64_t gpr[6];       /* rdi, rsi, rdx, rcx, r8, r9 */
    uint64_t xmm[8][2];    /* xmm0..xmm7 */
    size_t int_used;
    size_t sse_used;
    size_t stack_cursor;
    uint64_t stack_addr;   /* address of first stack arg = rsp + 8 */
    uint64_t raw_rsp;
    const weft_bridge_mem_ops *mem;
    char *errbuf;
    size_t errlen;
} unpack_state;

static int stack_read(unpack_state *st, size_t align, size_t len, void *dst)
{
    size_t slot_align, offset, slot;
    uint64_t addr;

    if (len == 0)
        return WEFT_OK;
    if (st->raw_rsp == 0) {
        set_error(st->errbuf, st->errlen,
                  "bridge: guest stack argument read requires non-NULL rsp");
        return WEFT_ERR_INVALID;
    }
    slot_align = align < 8 ? 8 : (align > 16 ? 16 : align);
    if (align_up(st->stack_cursor, slot_align, &offset) != 0 ||
        align_up(len, 8, &slot) != 0 || offset > SIZE_MAX - slot) {
        set_error(st->errbuf, st->errlen,
                  "bridge: guest stack argument offset overflow");
        return WEFT_ERR_INVALID;
    }
    if (st->stack_addr > UINT64_MAX - (uint64_t)offset) {
        set_error(st->errbuf, st->errlen,
                  "bridge: guest stack argument address overflow");
        return WEFT_ERR_INVALID;
    }
    addr = st->stack_addr + (uint64_t)offset;
    {
        int rc = mem_read_guest(st->mem, addr, dst, len);
        if (rc != WEFT_OK) {
            set_error(st->errbuf, st->errlen,
                      "bridge: failed to read %zu guest stack bytes at 0x%llx",
                      len, (unsigned long long)addr);
            return rc;
        }
    }
    st->stack_cursor = offset + slot;
    return WEFT_OK;
}

static int unpack_one(unpack_state *st, const weft_sig_type *type,
                      weft_abi_value *out)
{
    weft_x64_type_class cls;
    int rc;

    memset(out, 0, sizeof(*out));
    if (type == NULL) {
        set_error(st->errbuf, st->errlen, "bridge: NULL argument type");
        return WEFT_ERR_INVALID;
    }
    if (type->kind == WEFT_SIG_VA_LIST) {
        set_error(st->errbuf, st->errlen,
                  "bridge: guest va_list ('A') argument conversion is "
                  "deferred to task 4.4");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (type->kind == WEFT_SIG_VOID || type->kind == WEFT_SIG_VAARGS) {
        set_error(st->errbuf, st->errlen,
                  "bridge: invalid argument type '%s'",
                  weft_sig_kind_name(type->kind));
        return WEFT_ERR_UNSUPPORTED;
    }
    rc = weft_x64_classify_type(type, &cls, st->errbuf, st->errlen);
    if (rc != WEFT_OK)
        return rc;

    if (cls.is_void || cls.size == 0) {
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = 0;
        out->ptr = NULL;
        return WEFT_OK;
    }

    /* long double / x87 class is passed in memory on the x86_64 stack. */
    if (type->kind == WEFT_SIG_LONG_DOUBLE) {
        unsigned char raw[16];
        rc = stack_read(st, cls.align, 16, raw);
        if (rc != WEFT_OK)
            return rc;
        out->kind = WEFT_ABI_VALUE_LONG_DOUBLE;
        memcpy(out->bytes, raw, 16);
        return WEFT_OK;
    }

    if (weft_x64_class_passed_in_memory(&cls)) {
        unsigned char *buf = (unsigned char *)calloc(1, cls.size);
        if (buf == NULL) {
            set_error(st->errbuf, st->errlen, "bridge: out of memory");
            return WEFT_ERR_NOMEM;
        }
        rc = stack_read(st, cls.align, cls.size, buf);
        if (rc != WEFT_OK) {
            free(buf);
            return rc;
        }
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->ptr = buf;
        out->size = cls.size;
        if (cls.size <= 16)
            memcpy(out->bytes, buf, cls.size);
        return WEFT_OK;
    }

    /* Register-classified scalar or <=16-byte aggregate. */
    {
        size_t need_int = 0, need_sse = 0;
        int j;
        for (j = 0; j < cls.num_eightbytes && j < 2; j++) {
            if (cls.cls[j] == WEFT_X64_CLASS_INTEGER)
                need_int++;
            else if (cls.cls[j] == WEFT_X64_CLASS_SSE)
                need_sse++;
            else if (cls.cls[j] != WEFT_X64_CLASS_NO_CLASS) {
                set_error(st->errbuf, st->errlen,
                          "bridge: unsupported argument class %s",
                          weft_x64_class_name(cls.cls[j]));
                return WEFT_ERR_UNSUPPORTED;
            }
        }

        if (st->int_used + need_int > 6 || st->sse_used + need_sse > 8) {
            /* Whole argument spills to stack; no partial register use. */
            if (is_integer_kind(type->kind)) {
                unsigned char sb[8];
                size_t n = cls.size < 8 ? cls.size : 8;
                memset(sb, 0, sizeof(sb));
                rc = stack_read(st, cls.align, n, sb);
                if (rc != WEFT_OK)
                    return rc;
                out->kind = WEFT_ABI_VALUE_INT;
                out->u64 = normalize_arg_int(type->kind, read_le(sb, n));
                return WEFT_OK;
            }
            if (type->kind == WEFT_SIG_F32) {
                unsigned char sb[4];
                rc = stack_read(st, cls.align, 4, sb);
                if (rc != WEFT_OK)
                    return rc;
                out->kind = WEFT_ABI_VALUE_F32;
                out->u64 = read_le(sb, 4);
                return WEFT_OK;
            }
            if (type->kind == WEFT_SIG_F64) {
                unsigned char sb[8];
                rc = stack_read(st, cls.align, 8, sb);
                if (rc != WEFT_OK)
                    return rc;
                out->kind = WEFT_ABI_VALUE_F64;
                out->u64 = read_le(sb, 8);
                return WEFT_OK;
            }
            {
                unsigned char *buf = (unsigned char *)calloc(1, cls.size);
                if (buf == NULL) {
                    set_error(st->errbuf, st->errlen,
                              "bridge: out of memory");
                    return WEFT_ERR_NOMEM;
                }
                rc = stack_read(st, cls.align, cls.size, buf);
                if (rc != WEFT_OK) {
                    free(buf);
                    return rc;
                }
                out->kind = WEFT_ABI_VALUE_MEMORY;
                out->ptr = buf;
                out->size = cls.size;
                if (cls.size <= 16)
                    memcpy(out->bytes, buf, cls.size);
                return WEFT_OK;
            }
        }

        if (is_integer_kind(type->kind)) {
            uint64_t raw = st->gpr[st->int_used++];
            out->kind = WEFT_ABI_VALUE_INT;
            out->u64 = normalize_arg_int(type->kind, raw);
            return WEFT_OK;
        }
        if (type->kind == WEFT_SIG_F32) {
            out->kind = WEFT_ABI_VALUE_F32;
            out->u64 = st->xmm[st->sse_used++][0] & 0xFFFFFFFFULL;
            return WEFT_OK;
        }
        if (type->kind == WEFT_SIG_F64) {
            out->kind = WEFT_ABI_VALUE_F64;
            out->u64 = st->xmm[st->sse_used++][0];
            return WEFT_OK;
        }

        /* Register-classified aggregate (struct/union <=16B). */
        {
            unsigned char tmp[16];
            unsigned char *buf;
            int next_int = 0, next_sse = 0;
            memset(tmp, 0, sizeof(tmp));
            for (j = 0; j < cls.num_eightbytes && j < 2; j++) {
                uint64_t eight = 0;
                weft_x64_class c = cls.cls[j];
                if (c == WEFT_X64_CLASS_NO_CLASS)
                    continue;
                if (c == WEFT_X64_CLASS_INTEGER) {
                    if (next_int == 0)
                        eight = st->gpr[st->int_used++];
                    else if (next_int == 1)
                        eight = st->gpr[st->int_used++];
                    else {
                        set_error(st->errbuf, st->errlen,
                                  "bridge: too many INTEGER argument "
                                  "eightbytes");
                        return WEFT_ERR_UNSUPPORTED;
                    }
                    next_int++;
                } else if (c == WEFT_X64_CLASS_SSE) {
                    eight = st->xmm[st->sse_used++][0];
                    next_sse++;
                    (void)next_sse;
                } else {
                    set_error(st->errbuf, st->errlen,
                              "bridge: unsupported aggregate argument class %s",
                              weft_x64_class_name(c));
                    return WEFT_ERR_UNSUPPORTED;
                }
                write_le(tmp + (size_t)j * 8u, eight, 8);
            }
            buf = (unsigned char *)calloc(1, cls.size);
            if (buf == NULL) {
                set_error(st->errbuf, st->errlen, "bridge: out of memory");
                return WEFT_ERR_NOMEM;
            }
            memcpy(buf, tmp, cls.size < 16 ? cls.size : 16);
            out->kind = WEFT_ABI_VALUE_MEMORY;
            out->ptr = buf;
            out->size = cls.size;
            if (cls.size <= 16)
                memcpy(out->bytes, tmp, cls.size);
            return WEFT_OK;
        }
    }
}

static void free_values_partial(weft_abi_value *args, size_t count)
{
    size_t i;

    if (args == NULL)
        return;
    for (i = 0; i < count; i++) {
        if (args[i].kind == WEFT_ABI_VALUE_MEMORY && args[i].ptr != NULL)
            free((void *)args[i].ptr);
    }
    free(args);
}

static int unpack_types(const weft_sig_type *ret_type,
                        const weft_sig_type *arg_types, size_t nargs,
                        const weft_bridge_frame *frame,
                        weft_abi_value **out_args, size_t *out_count,
                        uint64_t *out_sret_addr,
                        char *errbuf, size_t errlen)
{
    weft_x64_type_class ret_cls;
    unpack_state st;
    weft_abi_value *args = NULL;
    uint64_t sret = 0;
    size_t i;
    int rc;

    if (out_args != NULL)
        *out_args = NULL;
    if (out_count != NULL)
        *out_count = 0;
    if (out_sret_addr != NULL)
        *out_sret_addr = 0;
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (ret_type == NULL || frame == NULL || out_args == NULL ||
        out_count == NULL) {
        set_error(errbuf, errlen, "bridge: NULL unpack argument");
        return WEFT_ERR_INVALID;
    }
    if (nargs > 0 && arg_types == NULL) {
        set_error(errbuf, errlen, "bridge: NULL argument types");
        return WEFT_ERR_INVALID;
    }
    if (nargs > WEFT_SIG_MAX_ARGS) {
        set_error(errbuf, errlen, "bridge: too many arguments");
        return WEFT_ERR_UNSUPPORTED;
    }

    rc = weft_x64_classify_type(ret_type, &ret_cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    memset(&st, 0, sizeof(st));
    st.gpr[0] = frame->regs.rdi;
    st.gpr[1] = frame->regs.rsi;
    st.gpr[2] = frame->regs.rdx;
    st.gpr[3] = frame->regs.rcx;
    st.gpr[4] = frame->regs.r8;
    st.gpr[5] = frame->regs.r9;
    for (i = 0; i < 8; i++) {
        st.xmm[i][0] = frame->regs.xmm[i][0];
        st.xmm[i][1] = frame->regs.xmm[i][1];
    }
    st.raw_rsp = frame->regs.rsp;
    st.stack_addr = frame->regs.rsp + 8u;
    st.mem = &frame->mem;
    st.errbuf = errbuf;
    st.errlen = errlen;

    if (ret_cls.is_memory) {
        sret = frame->regs.rdi;
        if (sret == 0) {
            set_error(errbuf, errlen,
                      "bridge: MEMORY return requires hidden sret pointer in "
                      "rdi");
            return WEFT_ERR_INVALID;
        }
        st.int_used = 1;
    }
    if (out_sret_addr != NULL)
        *out_sret_addr = sret;

    if (nargs == 0) {
        *out_args = NULL;
        *out_count = 0;
        return WEFT_OK;
    }
    args = (weft_abi_value *)calloc(nargs, sizeof(*args));
    if (args == NULL) {
        set_error(errbuf, errlen, "bridge: out of memory");
        return WEFT_ERR_NOMEM;
    }
    for (i = 0; i < nargs; i++) {
        rc = unpack_one(&st, &arg_types[i], &args[i]);
        if (rc != WEFT_OK) {
            free_values_partial(args, i + 1);
            return rc;
        }
    }
    *out_args = args;
    *out_count = nargs;
    return WEFT_OK;
}

int weft_bridge_unpack_args(const weft_sig_parsed *sig,
                            const weft_bridge_frame *frame,
                            weft_abi_value **out_args, size_t *out_count,
                            uint64_t *out_sret_addr,
                            char *errbuf, size_t errlen)
{
    if (sig == NULL) {
        if (errbuf != NULL && errlen > 0)
            errbuf[0] = '\0';
        set_error(errbuf, errlen, "bridge: NULL signature");
        return WEFT_ERR_INVALID;
    }
    return unpack_types(&sig->ret, sig->args, sig->arg_count, frame, out_args,
                        out_count, out_sret_addr, errbuf, errlen);
}

void weft_bridge_values_free(weft_abi_value *args, size_t count)
{
    free_values_partial(args, count);
}

/* ---- return value writeback ---- */

static void clear_return_regs(weft_bridge_frame *out)
{
    out->regs.rax = 0;
    out->regs.rdx = 0;
    out->regs.xmm[0][0] = 0;
    out->regs.xmm[0][1] = 0;
    out->regs.xmm[1][0] = 0;
    out->regs.xmm[1][1] = 0;
    memset(out->x87_ret, 0, sizeof(out->x87_ret));
}

static int get_memory_bytes(const weft_abi_value *rv, size_t need,
                            const unsigned char **src, char *errbuf,
                            size_t errlen)
{
    if (rv->kind != WEFT_ABI_VALUE_MEMORY) {
        set_error(errbuf, errlen,
                  "bridge: aggregate return expects MEMORY value");
        return WEFT_ERR_INVALID;
    }
    if (rv->ptr != NULL && rv->size >= need) {
        *src = (const unsigned char *)rv->ptr;
        return WEFT_OK;
    }
    if (rv->size >= need && need <= 16) {
        *src = rv->bytes;
        return WEFT_OK;
    }
    set_error(errbuf, errlen,
              "bridge: aggregate return buffer too small (%zu < %zu)",
              rv->size, need);
    return WEFT_ERR_INVALID;
}

int weft_bridge_pack_return(const weft_sig_type *ret_type,
                            const weft_abi_value *ret_value,
                            uint64_t sret_addr,
                            const weft_bridge_mem_ops *mem,
                            const weft_bridge_frame *in_frame,
                            weft_bridge_frame *out,
                            char *errbuf, size_t errlen)
{
    weft_x64_type_class cls;
    const weft_bridge_mem_ops *mops;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (ret_type == NULL || ret_value == NULL || out == NULL) {
        set_error(errbuf, errlen, "bridge: NULL return pack argument");
        return WEFT_ERR_INVALID;
    }
    if (in_frame != NULL) {
        if (out != in_frame)
            *out = *in_frame;
    } else {
        memset(out, 0, sizeof(*out));
    }
    mops = mem != NULL ? mem : &out->mem;
    clear_return_regs(out);

    rc = weft_x64_classify_type(ret_type, &cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (ret_type->kind == WEFT_SIG_VOID || cls.is_void)
        return WEFT_OK;
    if (cls.size == 0)
        return WEFT_OK;

    if (is_integer_kind(ret_type->kind)) {
        if (ret_value->kind != WEFT_ABI_VALUE_INT) {
            set_error(errbuf, errlen,
                      "bridge: integer return expects INT value");
            return WEFT_ERR_INVALID;
        }
        out->regs.rax = ret_value->u64;
        return WEFT_OK;
    }
    if (ret_type->kind == WEFT_SIG_F32) {
        if (ret_value->kind != WEFT_ABI_VALUE_F32) {
            set_error(errbuf, errlen,
                      "bridge: float return expects F32 value");
            return WEFT_ERR_INVALID;
        }
        out->regs.xmm[0][0] = ret_value->u64 & 0xFFFFFFFFULL;
        return WEFT_OK;
    }
    if (ret_type->kind == WEFT_SIG_F64) {
        if (ret_value->kind != WEFT_ABI_VALUE_F64) {
            set_error(errbuf, errlen,
                      "bridge: double return expects F64 value");
            return WEFT_ERR_INVALID;
        }
        out->regs.xmm[0][0] = ret_value->u64;
        return WEFT_OK;
    }
    if (ret_type->kind == WEFT_SIG_LONG_DOUBLE) {
        if (ret_value->kind != WEFT_ABI_VALUE_LONG_DOUBLE) {
            set_error(errbuf, errlen,
                      "bridge: long double return expects LONG_DOUBLE value");
            return WEFT_ERR_INVALID;
        }
        memcpy(out->x87_ret, ret_value->bytes, 16);
        return WEFT_OK;
    }
    if (ret_type->kind == WEFT_SIG_STRUCT ||
        ret_type->kind == WEFT_SIG_UNION) {
        const unsigned char *src = NULL;
        rc = get_memory_bytes(ret_value, cls.size, &src, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;

        if (cls.is_memory) {
            if (sret_addr == 0) {
                set_error(errbuf, errlen,
                          "bridge: MEMORY return missing hidden sret address");
                return WEFT_ERR_INVALID;
            }
            rc = mem_write_guest(mops, sret_addr, src, cls.size);
            if (rc != WEFT_OK) {
                set_error(errbuf, errlen,
                          "bridge: failed to write %zu sret bytes to guest "
                          "address 0x%llx",
                          cls.size, (unsigned long long)sret_addr);
                return rc;
            }
            out->regs.rax = sret_addr;
            return WEFT_OK;
        }
        if (cls.cls[0] == WEFT_X64_CLASS_X87 &&
            cls.cls[1] == WEFT_X64_CLASS_X87UP) {
            memcpy(out->x87_ret, src, cls.size < 16 ? cls.size : 16);
            return WEFT_OK;
        }

        /* Register-classified aggregate <=16B. */
        {
            unsigned char tmp[16];
            int int_ret = 0, sse_ret = 0;
            int j;
            memset(tmp, 0, sizeof(tmp));
            memcpy(tmp, src, cls.size < 16 ? cls.size : 16);
            for (j = 0; j < cls.num_eightbytes && j < 2; j++) {
                uint64_t eight = read_le(tmp + (size_t)j * 8u, 8);
                weft_x64_class c = cls.cls[j];
                if (c == WEFT_X64_CLASS_NO_CLASS)
                    continue;
                if (c == WEFT_X64_CLASS_INTEGER) {
                    if (int_ret == 0)
                        out->regs.rax = eight;
                    else if (int_ret == 1)
                        out->regs.rdx = eight;
                    else {
                        set_error(errbuf, errlen,
                                  "bridge: too many INTEGER return "
                                  "eightbytes");
                        return WEFT_ERR_UNSUPPORTED;
                    }
                    int_ret++;
                } else if (c == WEFT_X64_CLASS_SSE) {
                    if (sse_ret == 0)
                        out->regs.xmm[0][0] = eight;
                    else if (sse_ret == 1)
                        out->regs.xmm[1][0] = eight;
                    else {
                        set_error(errbuf, errlen,
                                  "bridge: too many SSE return eightbytes");
                        return WEFT_ERR_UNSUPPORTED;
                    }
                    sse_ret++;
                } else {
                    set_error(errbuf, errlen,
                              "bridge: unsupported aggregate return class %s",
                              weft_x64_class_name(c));
                    return WEFT_ERR_UNSUPPORTED;
                }
            }
            return WEFT_OK;
        }
    }

    set_error(errbuf, errlen, "bridge: unsupported return type '%s'",
              weft_sig_kind_name(ret_type->kind));
    return WEFT_ERR_UNSUPPORTED;
}

/* ---- host invocation ---- */

static int check_arg_types(const weft_sig_type *types, size_t n,
                           char *errbuf, size_t errlen)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (types[i].kind == WEFT_SIG_VA_LIST) {
            set_error(errbuf, errlen,
                      "bridge: va_list ('A') argument conversion is deferred "
                      "to task 4.4");
            return WEFT_ERR_UNSUPPORTED;
        }
        if (types[i].kind == WEFT_SIG_VOID ||
            types[i].kind == WEFT_SIG_VAARGS) {
            set_error(errbuf, errlen,
                      "bridge: invalid argument type '%s' at index %zu",
                      weft_sig_kind_name(types[i].kind), i);
            return WEFT_ERR_UNSUPPORTED;
        }
    }
    return WEFT_OK;
}

static int invoke_cif(weft_stub_cif *cif, const void *fn,
                      const weft_sig_type *ret_type,
                      const weft_abi_value *args, size_t nargs,
                      uint64_t sret_addr, const weft_bridge_frame *in_frame,
                      weft_bridge_frame *out, char *errbuf, size_t errlen)
{
    weft_x64_type_class ret_cls;
    weft_abi_value ret_out;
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
                      "bridge: MEMORY return requires hidden sret pointer");
            return WEFT_ERR_INVALID;
        }
        agg_size = ret_cls.size > 0 ? ret_cls.size : 1;
        agg_buf = (unsigned char *)calloc(1, agg_size);
        if (agg_buf == NULL) {
            set_error(errbuf, errlen, "bridge: out of memory");
            return WEFT_ERR_NOMEM;
        }
        ret_out.kind = WEFT_ABI_VALUE_MEMORY;
        ret_out.ptr = agg_buf;
        ret_out.size = agg_size;
    }

    rc = weft_stub_cif_call(cif, (void *)(uintptr_t)fn, args, &ret_out,
                            errbuf, errlen);
    if (rc == WEFT_OK) {
        rc = weft_bridge_pack_return(ret_type, &ret_out, sret_addr,
                                     in_frame != NULL ? &in_frame->mem : NULL,
                                     in_frame, out, errbuf, errlen);
    }
    free(agg_buf);
    (void)nargs;
    return rc;
}

static int validate_callback_meta(const weft_reg_entry *meta,
                                  char *errbuf, size_t errlen)
{
    if (meta == NULL) {
        set_error(errbuf, errlen,
                  "bridge: variadic signature requires callback metadata");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (!weft_registry_entry_is_valid(meta)) {
        set_error(errbuf, errlen,
                  "bridge: hostfunc entry is tombstoned/unregistered");
        return WEFT_ERR_NOT_FOUND;
    }
    if (meta->c_entry == NULL || meta->c_parsed == NULL) {
        set_error(errbuf, errlen,
                  "bridge: callback metadata missing c_entry/c_parsed");
        return WEFT_ERR_INVALID;
    }
    if (meta->c_parsed->arg_count != 2 ||
        meta->c_parsed->args[0].kind != WEFT_SIG_PTR ||
        meta->c_parsed->args[1].kind != WEFT_SIG_PTR) {
        set_error(errbuf, errlen,
                  "bridge: callback signature must be vFpp-style "
                  "(two pointer args)");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (meta->callback_mode == WEFT_REG_CALLBACK_ARG) {
        if (meta->callback_arg_index < 0)
            return WEFT_ERR_INVALID;
    } else if (meta->callback_mode != WEFT_REG_CALLBACK_SIGNATURE) {
        set_error(errbuf, errlen,
                  "bridge: unsupported callback mode %d",
                  (int)meta->callback_mode);
        return WEFT_ERR_UNSUPPORTED;
    }
    return WEFT_OK;
}

static int value_as_callback_ctx(const weft_abi_value *v, uint64_t *out)
{
    if (v->kind == WEFT_ABI_VALUE_INT || v->kind == WEFT_ABI_VALUE_F32 ||
        v->kind == WEFT_ABI_VALUE_F64) {
        *out = v->u64;
        return WEFT_OK;
    }
    if (v->kind == WEFT_ABI_VALUE_MEMORY && v->size <= 8) {
        const unsigned char *p = v->ptr != NULL ? (const unsigned char *)v->ptr
                                                : v->bytes;
        *out = read_le(p, v->size);
        return WEFT_OK;
    }
    return WEFT_ERR_UNSUPPORTED;
}

/* Build the complete type list from fixed sig + runtime callback output, then
 * unpack guest args and call host through a variadic libffi CIF. */
static int call_variadic(const void *entry, const weft_sig_parsed *parsed,
                         const weft_reg_entry *meta,
                         const weft_bridge_frame *in, weft_bridge_frame *out,
                         char *errbuf, size_t errlen)
{
    weft_abi_value *fixed_vals = NULL;
    weft_abi_value *all_vals = NULL;
    size_t fixed_count = 0, all_count = 0;
    uint64_t sret_addr = 0;
    uint64_t ctx_bits = 0;
    char out_sig[512];
    weft_abi_value cb_args[2];
    weft_abi_value cb_ret;
    weft_sig_parsed *runtime_sig = NULL;
    weft_sig_type *all_types = NULL;
    weft_stub_cif *cif = NULL;
    size_t total;
    int rc;
    size_t idx;

    rc = validate_callback_meta(meta, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    /* Unpack fixed args just to derive callback ctx and hidden sret. */
    rc = unpack_types(&parsed->ret, parsed->args, parsed->arg_count, in,
                      &fixed_vals, &fixed_count, &sret_addr, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (meta->callback_mode == WEFT_REG_CALLBACK_ARG) {
        idx = (size_t)meta->callback_arg_index;
        if (idx >= fixed_count) {
            weft_bridge_values_free(fixed_vals, fixed_count);
            set_error(errbuf, errlen,
                      "bridge: callback_arg_index %zu out of range (%zu fixed "
                      "args)",
                      idx, fixed_count);
            return WEFT_ERR_INVALID;
        }
    } else {
        idx = fixed_count > 0 ? fixed_count - 1 : 0;
    }
    if (fixed_count > 0) {
        rc = value_as_callback_ctx(&fixed_vals[idx], &ctx_bits);
        if (rc != WEFT_OK) {
            weft_bridge_values_free(fixed_vals, fixed_count);
            set_error(errbuf, errlen,
                      "bridge: selected fixed callback arg is not a scalar");
            return rc;
        }
    }
    weft_bridge_values_free(fixed_vals, fixed_count);
    fixed_vals = NULL;

    memset(out_sig, 0, sizeof(out_sig));
    cb_args[0] = (weft_abi_value){0};
    cb_args[1] = (weft_abi_value){0};
    cb_args[0].kind = WEFT_ABI_VALUE_INT;
    cb_args[0].u64 = ctx_bits;
    cb_args[1].kind = WEFT_ABI_VALUE_INT;
    cb_args[1].u64 = (uint64_t)(uintptr_t)out_sig;
    memset(&cb_ret, 0, sizeof(cb_ret));
    rc = weft_stub_call((void *)(uintptr_t)meta->c_entry, meta->c_parsed,
                        cb_args, &cb_ret, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    out_sig[sizeof(out_sig) - 1] = '\0';
    if (out_sig[0] == '\0') {
        set_error(errbuf, errlen,
                  "bridge: runtime signature callback returned empty string");
        return WEFT_ERR_SIGNATURE;
    }
    rc = weft_sig_parse(out_sig, &runtime_sig, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (parsed->arg_count > WEFT_SIG_MAX_ARGS ||
        runtime_sig->arg_count >
            WEFT_SIG_MAX_ARGS - parsed->arg_count) {
        weft_sig_free(runtime_sig);
        set_error(errbuf, errlen, "bridge: too many variadic arguments");
        return WEFT_ERR_UNSUPPORTED;
    }
    total = parsed->arg_count + runtime_sig->arg_count;
    if (total > 0) {
        all_types = (weft_sig_type *)calloc(total, sizeof(*all_types));
        if (all_types == NULL) {
            weft_sig_free(runtime_sig);
            set_error(errbuf, errlen, "bridge: out of memory");
            return WEFT_ERR_NOMEM;
        }
        if (parsed->arg_count > 0)
            memcpy(all_types, parsed->args,
                   parsed->arg_count * sizeof(*all_types));
        for (size_t i = 0; i < runtime_sig->arg_count; ++i) {
            rc = weft_va_promote_type(&runtime_sig->args[i],
                                      &all_types[parsed->arg_count + i],
                                      errbuf, errlen);
            if (rc != WEFT_OK)
                goto done;
        }
    }
    rc = check_arg_types(all_types, total, errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;

    rc = weft_stub_cif_from_types(&parsed->ret, all_types, total,
                                  parsed->arg_count, &cif, errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;

    rc = unpack_types(&parsed->ret, all_types, total, in, &all_vals,
                      &all_count, &sret_addr, errbuf, errlen);
    if (rc != WEFT_OK)
        goto done;

    rc = invoke_cif(cif, entry, &parsed->ret, all_vals, all_count, sret_addr,
                    in, out, errbuf, errlen);

done:
    weft_bridge_values_free(all_vals, all_count);
    free(all_types);
    weft_stub_cif_destroy(cif);
    weft_sig_free(runtime_sig);
    return rc;
}

int weft_bridge_call_direct(const void *entry, const weft_sig_parsed *parsed,
                            const weft_reg_entry *meta,
                            const weft_bridge_frame *in,
                            weft_bridge_frame *out,
                            char *errbuf, size_t errlen)
{
    weft_bridge_frame local_in;
    weft_bridge_frame *use_in = &local_in;
    weft_abi_value *args = NULL;
    size_t count = 0;
    uint64_t sret_addr = 0;
    weft_stub_cif *cif = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (entry == NULL || parsed == NULL || in == NULL || out == NULL) {
        set_error(errbuf, errlen,
                  "bridge: NULL entry/signature/input/output frame");
        return WEFT_ERR_INVALID;
    }
    if (meta != NULL && !weft_registry_entry_is_valid(meta)) {
        set_error(errbuf, errlen,
                  "bridge: hostfunc entry is tombstoned/unregistered");
        return WEFT_ERR_NOT_FOUND;
    }
    local_in = *in;
    use_in = &local_in;

    if (parsed->is_variadic) {
        if (meta != NULL && meta->vaargs_policy != WEFT_VAARGS_NONE &&
            meta->callback_mode == WEFT_REG_CALLBACK_NONE) {
            set_error(errbuf, errlen,
                      "bridge: NULL_TERMINATED vaargs policy dispatch is "
                      "deferred to task 4.4");
            return WEFT_ERR_UNSUPPORTED;
        }
        return call_variadic(entry, parsed, meta, use_in, out, errbuf, errlen);
    }

    rc = check_arg_types(parsed->args, parsed->arg_count, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (parsed->ret.kind == WEFT_SIG_VA_LIST) {
        set_error(errbuf, errlen,
                  "bridge: va_list ('A') return conversion is deferred to "
                  "task 4.4");
        return WEFT_ERR_UNSUPPORTED;
    }

    rc = unpack_types(&parsed->ret, parsed->args, parsed->arg_count, use_in,
                      &args, &count, &sret_addr, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    rc = weft_stub_cif_from_sig(parsed, &cif, errbuf, errlen);
    if (rc != WEFT_OK) {
        weft_bridge_values_free(args, count);
        return rc;
    }
    rc = invoke_cif(cif, entry, &parsed->ret, args, count, sret_addr, use_in,
                    out, errbuf, errlen);
    weft_stub_cif_destroy(cif);
    weft_bridge_values_free(args, count);
    return rc;
}

int weft_bridge_call_entry(const weft_reg_entry *entry,
                           const weft_bridge_frame *in, weft_bridge_frame *out,
                           char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (entry == NULL || in == NULL || out == NULL) {
        set_error(errbuf, errlen, "bridge: NULL entry/input/output frame");
        return WEFT_ERR_INVALID;
    }
    if (!weft_registry_entry_is_valid(entry)) {
        set_error(errbuf, errlen,
                  "bridge: hostfunc entry '%s' is tombstoned/unregistered",
                  entry->name != NULL ? entry->name : "(unknown)");
        return WEFT_ERR_NOT_FOUND;
    }
    if (entry->kind != WEFT_REG_KIND_FUNC) {
        set_error(errbuf, errlen,
                  "bridge: hostdata entry '%s' is not callable",
                  entry->name != NULL ? entry->name : "(unknown)");
        return WEFT_ERR_CONFLICT;
    }
    if (entry->parsed == NULL || entry->signature == NULL) {
        set_error(errbuf, errlen,
                  "bridge: hostfunc entry '%s' has no parsed signature",
                  entry->name != NULL ? entry->name : "(unknown)");
        return WEFT_ERR_INVALID;
    }
    return weft_bridge_call_direct(entry->host_entry != NULL
                                       ? entry->host_entry
                                       : entry->entry,
                                   entry->parsed, entry, in, out, errbuf,
                                   errlen);
}

int weft_bridge_dispatch_frame(weft_registry *reg, uint32_t token,
                               const weft_bridge_frame *in,
                               weft_bridge_frame *out, char *errbuf,
                               size_t errlen)
{
    const weft_reg_entry *entry = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (reg == NULL || in == NULL || out == NULL) {
        set_error(errbuf, errlen, "bridge: NULL registry/input/output frame");
        return WEFT_ERR_INVALID;
    }
    if (token == 0) {
        set_error(errbuf, errlen, "bridge: token 0 is not a valid token");
        return WEFT_ERR_INVALID;
    }
    rc = weft_registry_find_by_token(reg, token, &entry);
    if (rc != WEFT_OK || entry == NULL) {
        set_error(errbuf, errlen,
                  "bridge: unknown hostfunc token %u", (unsigned)token);
        return WEFT_ERR_NOT_FOUND;
    }
    return weft_bridge_call_entry(entry, in, out, errbuf, errlen);
}

int weft_bridge_dispatch(weft_registry *reg, uint32_t token,
                         const weft_guest_regs *guest_regs,
                         weft_guest_regs *out_regs, char *errbuf,
                         size_t errlen)
{
    weft_bridge_frame in_frame, out_frame;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (reg == NULL || guest_regs == NULL) {
        set_error(errbuf, errlen, "bridge: NULL registry or guest regs");
        return WEFT_ERR_INVALID;
    }
    memset(&in_frame, 0, sizeof(in_frame));
    in_frame.regs = *guest_regs;
    memset(&out_frame, 0, sizeof(out_frame));
    rc = weft_bridge_dispatch_frame(reg, token, &in_frame, &out_frame, errbuf,
                                    errlen);
    if (rc == WEFT_OK && out_regs != NULL)
        *out_regs = out_frame.regs;
    return rc;
}
