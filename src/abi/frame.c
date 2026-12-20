#include "abi/frame.h"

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

static int is_scalar_int_kind(weft_sig_kind kind)
{
    return int_kind_bytes(kind) != 0;
}

uint64_t weft_abi_normalize_int(weft_sig_kind kind, uint64_t raw)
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

uint64_t weft_abi_register_int(weft_sig_kind kind, uint64_t raw)
{
    size_t bytes = int_kind_bytes(kind);
    unsigned bits;
    uint64_t mask, v;

    if (bytes == 0)
        return raw;
    bits = (unsigned)(bytes * 8u);
    mask = (bits >= 64) ? UINT64_MAX : (((uint64_t)1 << bits) - 1u);
    v = raw & mask;
    if (int_kind_is_signed(kind) && bits < 64) {
        if (v & ((uint64_t)1 << (bits - 1u)))
            v |= ~mask;
    }
    if (bits <= 32)
        v &= 0xFFFFFFFFULL;
    return v;
}

int weft_frame_align_up(size_t value, size_t align, size_t *out)
{
    size_t rem;
    if (out == NULL)
        return 1;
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

static uint64_t read_le32(const unsigned char *p)
{
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24);
}

static uint64_t read_le64(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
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

int weft_frame_write_stack_buf(unsigned char *stack, size_t stack_size,
                               size_t *cursor, size_t align,
                               const void *src, size_t len,
                               char *errbuf, size_t errlen)
{
    size_t slot_align, offset, slot;

    if (len == 0)
        return WEFT_OK;
    if (cursor == NULL) {
        set_error(errbuf, errlen, "frame: NULL stack cursor");
        return WEFT_ERR_INVALID;
    }
    slot_align = align < 8 ? 8 : (align > 16 ? 16 : align);
    if (weft_frame_align_up(*cursor, slot_align, &offset) != 0 ||
        weft_frame_align_up(len, 8, &slot) != 0 ||
        offset > SIZE_MAX - slot) {
        set_error(errbuf, errlen, "frame: stack offset overflow");
        return WEFT_ERR_INVALID;
    }
    if (stack == NULL || offset + slot > stack_size) {
        set_error(errbuf, errlen,
                  "frame: stack buffer too small (need %zu, have %zu)",
                  offset + slot, stack_size);
        return WEFT_ERR_INVALID;
    }
    memset(stack + offset, 0, slot);
    if (src != NULL)
        memcpy(stack + offset, src, len);
    *cursor = offset + slot;
    return WEFT_OK;
}

static int frame_check_bounds(const weft_frame_view *view, uint64_t addr,
                              size_t len, int check_stack, int is_write,
                              char *errbuf, size_t errlen)
{
    if (view == NULL)
        return WEFT_OK;
    if (view->guest_lo != 0 || view->guest_hi != 0) {
        if (view->guest_lo != 0 && addr < view->guest_lo) {
            set_error(errbuf, errlen,
                      "frame: guest %s 0x%llx below guest lo 0x%llx",
                      is_write ? "write" : "read",
                      (unsigned long long)addr,
                      (unsigned long long)view->guest_lo);
            return WEFT_ERR_INVALID;
        }
        if (view->guest_hi != 0 &&
            (addr > view->guest_hi || len > view->guest_hi - addr)) {
            set_error(errbuf, errlen,
                      "frame: guest %s 0x%llx+%zu exceeds guest hi 0x%llx",
                      is_write ? "write" : "read",
                      (unsigned long long)addr, len,
                      (unsigned long long)view->guest_hi);
            return WEFT_ERR_INVALID;
        }
    }
    if (check_stack && !view->stack_bounds_only_for_stack_args &&
        (view->stack_lo != 0 || view->stack_hi != 0)) {
        if (view->stack_lo != 0 && addr < view->stack_lo) {
            set_error(errbuf, errlen,
                      "frame: direct guest read 0x%llx below stack lo 0x%llx",
                      (unsigned long long)addr,
                      (unsigned long long)view->stack_lo);
            return WEFT_ERR_INVALID;
        }
        if (view->stack_hi != 0 &&
            (addr > view->stack_hi || len > view->stack_hi - addr)) {
            set_error(errbuf, errlen,
                      "frame: direct guest read 0x%llx+%zu exceeds stack hi 0x%llx",
                      (unsigned long long)addr, len,
                      (unsigned long long)view->stack_hi);
            return WEFT_ERR_INVALID;
        }
    }
    return WEFT_OK;
}

int weft_frame_read_mem(const weft_frame_view *view, uint64_t addr,
                        void *dst, size_t len, char *errbuf, size_t errlen)
{
    if (len == 0)
        return WEFT_OK;
    if (dst == NULL) {
        set_error(errbuf, errlen, "frame: NULL read destination");
        return WEFT_ERR_INVALID;
    }
    if (addr == 0 || addr > UINT64_MAX - (uint64_t)len) {
        set_error(errbuf, errlen, "frame: invalid guest read address 0x%llx+%zu",
                  (unsigned long long)addr, len);
        return WEFT_ERR_INVALID;
    }
    if (view != NULL && view->mem.read != NULL) {
        if (frame_check_bounds(view, addr, len, 0, 0, errbuf, errlen) !=
            WEFT_OK)
            return WEFT_ERR_INVALID;
        if (view->mem.read(view->mem.user, addr, dst, len) != 0) {
            set_error(errbuf, errlen,
                      "frame: guest memory read failed at 0x%llx (%zu bytes)",
                      (unsigned long long)addr, len);
            return WEFT_ERR_IO;
        }
        return WEFT_OK;
    }
    if (addr < 4096) {
        set_error(errbuf, errlen,
                  "frame: direct guest read address 0x%llx is below 4KiB",
                  (unsigned long long)addr);
        return WEFT_ERR_INVALID;
    }
    if (frame_check_bounds(view, addr, len, 1, 0, errbuf, errlen) != WEFT_OK)
        return WEFT_ERR_INVALID;
    memcpy(dst, (const void *)(uintptr_t)addr, len);
    return WEFT_OK;
}

int weft_frame_write_mem_ops(const weft_guest_mem_iface *mem, uint64_t addr,
                             const void *src, size_t len,
                             char *errbuf, size_t errlen)
{
    if (len == 0)
        return WEFT_OK;
    if (src == NULL) {
        set_error(errbuf, errlen, "frame: NULL write source");
        return WEFT_ERR_INVALID;
    }
    if (addr == 0 || addr > UINT64_MAX - (uint64_t)len) {
        set_error(errbuf, errlen, "frame: invalid guest write address 0x%llx+%zu",
                  (unsigned long long)addr, len);
        return WEFT_ERR_INVALID;
    }
    if (mem != NULL && mem->write != NULL) {
        if (mem->write(mem->user, addr, src, len) != 0) {
            set_error(errbuf, errlen,
                      "frame: guest memory write failed at 0x%llx (%zu bytes)",
                      (unsigned long long)addr, len);
            return WEFT_ERR_IO;
        }
        return WEFT_OK;
    }
    if (addr < 4096) {
        set_error(errbuf, errlen,
                  "frame: direct guest write address 0x%llx is below 4KiB",
                  (unsigned long long)addr);
        return WEFT_ERR_INVALID;
    }
    memcpy((void *)(uintptr_t)addr, src, len);
    return WEFT_OK;
}

int weft_frame_write_mem(const weft_frame_view *view, uint64_t addr,
                         const void *src, size_t len,
                         char *errbuf, size_t errlen)
{
    if (len == 0)
        return WEFT_OK;
    if (view != NULL && view->mem.write != NULL) {
        if (addr == 0 || addr > UINT64_MAX - (uint64_t)len) {
            set_error(errbuf, errlen,
                      "frame: invalid guest write address 0x%llx+%zu",
                      (unsigned long long)addr, len);
            return WEFT_ERR_INVALID;
        }
        if (frame_check_bounds(view, addr, len, 0, 1, errbuf, errlen) !=
            WEFT_OK)
            return WEFT_ERR_INVALID;
        return weft_frame_write_mem_ops(&view->mem, addr, src, len, errbuf,
                                        errlen);
    }
    if (src == NULL) {
        set_error(errbuf, errlen, "frame: NULL write source");
        return WEFT_ERR_INVALID;
    }
    if (addr == 0 || addr > UINT64_MAX - (uint64_t)len) {
        set_error(errbuf, errlen, "frame: invalid guest write address 0x%llx+%zu",
                  (unsigned long long)addr, len);
        return WEFT_ERR_INVALID;
    }
    if (addr < 4096) {
        set_error(errbuf, errlen,
                  "frame: direct guest write address 0x%llx is below 4KiB",
                  (unsigned long long)addr);
        return WEFT_ERR_INVALID;
    }
    if (frame_check_bounds(view, addr, len, 0, 1, errbuf, errlen) != WEFT_OK)
        return WEFT_ERR_INVALID;
    memcpy((void *)(uintptr_t)addr, src, len);
    return WEFT_OK;
}

int weft_frame_stack_address(weft_frame_view *view, size_t align, size_t len,
                             uint64_t *out_addr, size_t *out_slot,
                             char *errbuf, size_t errlen)
{
    size_t slot_align, offset, slot;
    uint64_t addr;

    if (view == NULL || out_addr == NULL || out_slot == NULL) {
        set_error(errbuf, errlen, "frame: NULL stack address argument");
        return WEFT_ERR_INVALID;
    }
    if (view->stack_addr == 0) {
        set_error(errbuf, errlen,
                  "frame: guest stack argument read requires non-NULL rsp");
        return WEFT_ERR_INVALID;
    }
    slot_align = align < 8 ? 8 : (align > 16 ? 16 : align);
    if (weft_frame_align_up(view->stack_off, slot_align, &offset) != 0 ||
        weft_frame_align_up(len, 8, &slot) != 0 ||
        offset > SIZE_MAX - slot ||
        view->stack_addr > UINT64_MAX - (uint64_t)offset) {
        set_error(errbuf, errlen, "frame: guest stack offset overflow");
        return WEFT_ERR_INVALID;
    }
    addr = view->stack_addr + (uint64_t)offset;
    if (view->stack_lo != 0 || view->stack_hi != 0) {
        if (view->stack_lo != 0 && addr < view->stack_lo) {
            set_error(errbuf, errlen,
                      "frame: guest stack read 0x%llx below stack lo 0x%llx",
                      (unsigned long long)addr,
                      (unsigned long long)view->stack_lo);
            return WEFT_ERR_INVALID;
        }
        if (view->stack_hi != 0 &&
            (addr > view->stack_hi || slot > view->stack_hi - addr)) {
            set_error(errbuf, errlen,
                      "frame: guest stack read 0x%llx+%zu exceeds stack hi 0x%llx",
                      (unsigned long long)addr, slot,
                      (unsigned long long)view->stack_hi);
            return WEFT_ERR_INVALID;
        }
    }
    *out_addr = addr;
    *out_slot = slot;
    view->stack_off = offset + slot;
    return WEFT_OK;
}

static int frame_read_stack_bytes(weft_frame_view *view, size_t align,
                                  size_t len, void *dst,
                                  char *errbuf, size_t errlen)
{
    uint64_t addr;
    size_t slot;
    int rc;

    if (len == 0)
        return WEFT_OK;
    rc = weft_frame_stack_address(view, align, len, &addr, &slot, errbuf,
                                  errlen);
    if (rc != WEFT_OK)
        return rc;
    return weft_frame_read_mem(view, addr, dst, len, errbuf, errlen);
}

static int frame_read_stack_slot8(weft_frame_view *view, size_t align,
                                  unsigned char sb[8],
                                  char *errbuf, size_t errlen)
{
    uint64_t addr;
    size_t slot;
    int rc;

    memset(sb, 0, 8);
    rc = weft_frame_stack_address(view, align, 8, &addr, &slot, errbuf,
                                  errlen);
    if (rc != WEFT_OK)
        return rc;
    return weft_frame_read_mem(view, addr, sb, 8, errbuf, errlen);
}

static int set_memory_from_bytes(weft_abi_value *out, const unsigned char *src,
                                 size_t size, int allocate_memory,
                                 char *errbuf, size_t errlen)
{
    memset(out, 0, sizeof(*out));
    out->kind = WEFT_ABI_VALUE_MEMORY;
    out->size = size;
    if (allocate_memory && size > 0) {
        unsigned char *buf = (unsigned char *)calloc(1, size);
        if (buf == NULL) {
            set_error(errbuf, errlen, "frame: out of memory");
            return WEFT_ERR_NOMEM;
        }
        memcpy(buf, src, size);
        out->ptr = buf;
    }
    if (size > 0)
        memcpy(out->bytes, src, size < 16 ? size : 16);
    return WEFT_OK;
}

static int frame_read_stack_aggregate(weft_frame_view *view,
                                      const weft_x64_type_class *cls,
                                      weft_abi_value *out,
                                      int allocate_memory,
                                      char *errbuf, size_t errlen)
{
    uint64_t addr;
    size_t slot;
    int rc;
    int want_alloc = allocate_memory ||
                     (view->mem.read != NULL && cls->size > 16);

    memset(out, 0, sizeof(*out));
    if (cls->size == 0) {
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = 0;
        out->ptr = NULL;
        return WEFT_OK;
    }
    if (want_alloc) {
        unsigned char *buf = (unsigned char *)calloc(1, cls->size);
        if (buf == NULL) {
            set_error(errbuf, errlen, "frame: out of memory");
            return WEFT_ERR_NOMEM;
        }
        rc = frame_read_stack_bytes(view, cls->align, cls->size, buf, errbuf,
                                    errlen);
        if (rc != WEFT_OK) {
            free(buf);
            return rc;
        }
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = cls->size;
        out->ptr = buf;
        memcpy(out->bytes, buf, cls->size < 16 ? cls->size : 16);
        return WEFT_OK;
    }
    rc = weft_frame_stack_address(view, cls->align, cls->size, &addr, &slot,
                                  errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    out->kind = WEFT_ABI_VALUE_MEMORY;
    out->size = cls->size;
    if (cls->size <= 16) {
        out->ptr = NULL;
        return weft_frame_read_mem(view, addr, out->bytes, cls->size, errbuf,
                                   errlen);
    }
    rc = weft_frame_read_mem(view, addr, out->bytes, 16, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    out->ptr = (const void *)(uintptr_t)addr;
    return WEFT_OK;
}

int weft_frame_read_arg(weft_frame_view *view, const weft_sig_type *type,
                        weft_abi_value *out, int allocate_memory,
                        char *errbuf, size_t errlen)
{
    weft_x64_type_class cls;
    int rc, j;
    size_t need_int = 0, need_sse = 0;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (view == NULL || type == NULL || out == NULL) {
        set_error(errbuf, errlen, "frame: NULL argument in read_arg");
        return WEFT_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    if (type->array_count == 0) {
        set_error(errbuf, errlen, "frame: array_count must be positive");
        return WEFT_ERR_INVALID;
    }
    if (type->kind == WEFT_SIG_VA_LIST) {
        if (!view->allow_va_list_ptr) {
            set_error(errbuf, errlen,
                      "frame: guest va_list ('A') argument conversion is "
                      "unsupported");
            return WEFT_ERR_UNSUPPORTED;
        }
        {
            weft_sig_type ptr_type;
            memset(&ptr_type, 0, sizeof(ptr_type));
            ptr_type.kind = WEFT_SIG_PTR;
            ptr_type.array_count = 1;
            return weft_frame_read_arg(view, &ptr_type, out, allocate_memory,
                                       errbuf, errlen);
        }
    }
    if (type->kind == WEFT_SIG_VOID || type->kind == WEFT_SIG_VAARGS) {
        set_error(errbuf, errlen, "frame: unsupported type '%s'",
                  weft_sig_kind_name(type->kind));
        return WEFT_ERR_UNSUPPORTED;
    }
    rc = weft_x64_classify_type(type, &cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (cls.is_void || cls.size == 0) {
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = 0;
        out->ptr = NULL;
        return WEFT_OK;
    }
    if (type->array_count == 1 && type->kind == WEFT_SIG_LONG_DOUBLE) {
        unsigned char raw[16];
        rc = frame_read_stack_bytes(view, cls.align, 16, raw, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        out->kind = WEFT_ABI_VALUE_LONG_DOUBLE;
        memcpy(out->bytes, raw, 16);
        return WEFT_OK;
    }

    if (weft_x64_class_passed_in_memory(&cls))
        return frame_read_stack_aggregate(view, &cls, out, allocate_memory,
                                          errbuf, errlen);

    for (j = 0; j < cls.num_eightbytes && j < 2; j++) {
        if (cls.cls[j] == WEFT_X64_CLASS_X87 ||
            cls.cls[j] == WEFT_X64_CLASS_X87UP) {
            set_error(errbuf, errlen,
                      "frame: aggregate containing long double is unsupported");
            return WEFT_ERR_UNSUPPORTED;
        }
        if (cls.cls[j] == WEFT_X64_CLASS_INTEGER)
            ++need_int;
        else if (cls.cls[j] == WEFT_X64_CLASS_SSE)
            ++need_sse;
        else if (cls.cls[j] != WEFT_X64_CLASS_NO_CLASS) {
            set_error(errbuf, errlen, "frame: unsupported argument class %s",
                      weft_x64_class_name(cls.cls[j]));
            return WEFT_ERR_UNSUPPORTED;
        }
    }

    if (type->array_count == 1 && is_scalar_int_kind(type->kind)) {
        uint64_t raw;
        if (view->int_used < 6) {
            raw = view->iregs[view->int_used++];
        } else {
            unsigned char sb[8];
            rc = frame_read_stack_slot8(view, cls.align, sb, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            raw = read_le64(sb);
        }
        out->kind = WEFT_ABI_VALUE_INT;
        out->u64 = weft_abi_normalize_int(type->kind, raw);
        return WEFT_OK;
    }
    if (type->array_count == 1 &&
        (type->kind == WEFT_SIG_F32 || type->kind == WEFT_SIG_F64)) {
        uint64_t raw;
        if (view->sse_used < 8) {
            raw = view->xmm[view->sse_used++][0];
        } else {
            unsigned char sb[8];
            rc = frame_read_stack_slot8(view, cls.align, sb, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            raw = read_le64(sb);
        }
        out->kind = type->kind == WEFT_SIG_F32 ? WEFT_ABI_VALUE_F32
                                               : WEFT_ABI_VALUE_F64;
        out->u64 = type->kind == WEFT_SIG_F32 ? (raw & 0xFFFFFFFFULL) : raw;
        return WEFT_OK;
    }

    if (view->int_used + need_int > 6 || view->sse_used + need_sse > 8)
        return frame_read_stack_aggregate(view, &cls, out, allocate_memory,
                                          errbuf, errlen);

    {
        unsigned char tmp[16];
        memset(tmp, 0, sizeof(tmp));
        for (j = 0; j < cls.num_eightbytes && j < 2; j++) {
            uint64_t eight = 0;
            if (cls.cls[j] == WEFT_X64_CLASS_INTEGER) {
                eight = view->iregs[view->int_used++];
            } else if (cls.cls[j] == WEFT_X64_CLASS_SSE) {
                eight = view->xmm[view->sse_used++][0];
            } else {
                continue;
            }
            write_le(tmp + (size_t)j * 8u, eight, 8);
        }
        return set_memory_from_bytes(out, tmp, cls.size, allocate_memory,
                                     errbuf, errlen);
    }
}

/* ---- x86_64 va_list reader ---- */

static int va_align_overflow(weft_va_list_x64 *ap, size_t align,
                             uint64_t *out_addr,
                             char *errbuf, size_t errlen)
{
    uint64_t p = (uint64_t)(uintptr_t)ap->overflow_arg_area;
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
    if (p > UINT64_MAX - pad) {
        set_error(errbuf, errlen, "va_arg: overflow pointer overflow");
        return WEFT_ERR_INVALID;
    }
    p += pad;
    ap->overflow_arg_area = (void *)(uintptr_t)p;
    *out_addr = p;
    return WEFT_OK;
}

static int va_advance_overflow(weft_va_list_x64 *ap, size_t bytes,
                               char *errbuf, size_t errlen)
{
    uint64_t p = (uint64_t)(uintptr_t)ap->overflow_arg_area;
    if (p > UINT64_MAX - (uint64_t)bytes) {
        set_error(errbuf, errlen, "va_arg: overflow pointer overflow");
        return WEFT_ERR_INVALID;
    }
    ap->overflow_arg_area = (void *)(uintptr_t)(p + (uint64_t)bytes);
    return WEFT_OK;
}

static int va_add_offset(uint64_t base, uint32_t off, uint64_t *out,
                         char *errbuf, size_t errlen)
{
    if (base == 0 || base > UINT64_MAX - (uint64_t)off) {
        set_error(errbuf, errlen, "va_arg: register save address overflow");
        return WEFT_ERR_INVALID;
    }
    *out = base + (uint64_t)off;
    return WEFT_OK;
}

int weft_frame_va_read(const weft_frame_view *view, uint64_t ptr,
                       weft_va_list_x64 *ap, char *errbuf, size_t errlen)
{
    unsigned char raw[WEFT_X64_VA_LIST_SIZE];
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (ap == NULL) {
        set_error(errbuf, errlen, "va_arg: NULL va_list output");
        return WEFT_ERR_INVALID;
    }
    memset(ap, 0, sizeof(*ap));
    if (ptr == 0) {
        set_error(errbuf, errlen, "va_arg: NULL va_list pointer");
        return WEFT_ERR_INVALID;
    }
    rc = weft_frame_read_mem(view, ptr, raw, sizeof(raw), errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    ap->gp_offset = (uint32_t)read_le32(raw + 0);
    ap->fp_offset = (uint32_t)read_le32(raw + 4);
    ap->overflow_arg_area = (void *)(uintptr_t)read_le64(raw + 8);
    ap->reg_save_area = (void *)(uintptr_t)read_le64(raw + 16);
    if (!weft_va_list_x64_offsets_valid(ap->gp_offset, ap->fp_offset) ||
        ap->reg_save_area == NULL || ap->overflow_arg_area == NULL) {
        set_error(errbuf, errlen,
                  "va_arg: invalid or corrupted guest va_list (gp=%u fp=%u)",
                  ap->gp_offset, ap->fp_offset);
        return WEFT_ERR_INVALID;
    }
    return WEFT_OK;
}

static int va_set_memory_value(weft_abi_value *out, const unsigned char *raw,
                               size_t size, int allocate_memory,
                               char *errbuf, size_t errlen)
{
    return set_memory_from_bytes(out, raw, size, allocate_memory, errbuf,
                                 errlen);
}

static int va_read_overflow_memory(weft_frame_view *view, weft_va_list_x64 *ap,
                                   const weft_x64_type_class *cls,
                                   weft_abi_value *out, int allocate_memory,
                                   char *errbuf, size_t errlen)
{
    uint64_t addr;
    size_t size = cls->size;
    size_t slot;
    int rc;
    int want_alloc = allocate_memory ||
                     (view != NULL && view->mem.read != NULL);

    memset(out, 0, sizeof(*out));
    out->kind = WEFT_ABI_VALUE_MEMORY;
    out->size = size;
    if (size == 0) {
        out->ptr = NULL;
        return WEFT_OK;
    }
    rc = va_align_overflow(ap, cls->align, &addr, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (want_alloc) {
        unsigned char *buf = (unsigned char *)calloc(1, size);
        if (buf == NULL) {
            set_error(errbuf, errlen, "va_arg: out of memory");
            return WEFT_ERR_NOMEM;
        }
        rc = weft_frame_read_mem(view, addr, buf, size, errbuf, errlen);
        if (rc != WEFT_OK) {
            free(buf);
            return rc;
        }
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = size;
        out->ptr = buf;
        memcpy(out->bytes, buf, size < 16 ? size : 16);
    } else if (size <= 16) {
        rc = weft_frame_read_mem(view, addr, out->bytes, size, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        out->ptr = NULL;
    } else {
        rc = weft_frame_read_mem(view, addr, out->bytes, 16, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        out->ptr = (const void *)(uintptr_t)addr;
    }
    if (weft_frame_align_up(size, 8, &slot) != 0) {
        if (out->ptr != NULL && want_alloc)
            free((void *)out->ptr);
        out->ptr = NULL;
        out->size = 0;
        set_error(errbuf, errlen, "va_arg: struct size overflow");
        return WEFT_ERR_INVALID;
    }
    rc = va_advance_overflow(ap, slot, errbuf, errlen);
    if (rc != WEFT_OK) {
        if (out->ptr != NULL && want_alloc)
            free((void *)out->ptr);
        out->ptr = NULL;
        out->size = 0;
    }
    return rc;
}

static int va_read_overflow_scalar(weft_frame_view *view, weft_va_list_x64 *ap,
                                   size_t bytes, size_t advance,
                                   unsigned char *dst,
                                   char *errbuf, size_t errlen)
{
    uint64_t addr;
    int rc;

    rc = va_align_overflow(ap, 8, &addr, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    memset(dst, 0, advance < 8 ? 8 : advance);
    rc = weft_frame_read_mem(view, addr, dst, bytes, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    return va_advance_overflow(ap, advance, errbuf, errlen);
}

int weft_frame_va_arg(weft_frame_view *view, weft_va_list_x64 *ap,
                      const weft_sig_type *type, weft_abi_value *out,
                      int allocate_memory, char *errbuf, size_t errlen)
{
    weft_x64_type_class cls;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (type == NULL || out == NULL) {
        set_error(errbuf, errlen, "va_arg: NULL argument");
        return WEFT_ERR_INVALID;
    }
    memset(out, 0, sizeof(*out));
    if (ap == NULL ||
        !weft_va_list_x64_offsets_valid(ap->gp_offset, ap->fp_offset) ||
        ap->reg_save_area == NULL || ap->overflow_arg_area == NULL) {
        set_error(errbuf, errlen, "va_arg: corrupted va_list");
        return WEFT_ERR_INVALID;
    }
    if (type->array_count == 0) {
        set_error(errbuf, errlen, "va_arg: array_count must be positive");
        return WEFT_ERR_INVALID;
    }
    if (type->kind == WEFT_SIG_VAARGS || type->kind == WEFT_SIG_VA_LIST) {
        set_error(errbuf, errlen, "va_arg: unsupported type '%s'",
                  weft_sig_kind_name(type->kind));
        return WEFT_ERR_UNSUPPORTED;
    }
    if (type->kind == WEFT_SIG_VOID) {
        set_error(errbuf, errlen, "va_arg: void is not a value type");
        return WEFT_ERR_UNSUPPORTED;
    }

    if (type->array_count == 1 && is_scalar_int_kind(type->kind)) {
        unsigned char slot[8];
        uint64_t raw;
        uint64_t base = (uint64_t)(uintptr_t)ap->reg_save_area;
        if (ap->gp_offset + 8u <= WEFT_X64_VA_GP_MAX * 8u) {
            uint64_t addr;
            rc = va_add_offset(base, ap->gp_offset, &addr, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            rc = weft_frame_read_mem(view, addr, slot, 8, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            raw = read_le64(slot);
            ap->gp_offset += 8u;
        } else {
            rc = va_read_overflow_scalar(view, ap, 8, 8, slot, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            raw = read_le64(slot);
        }
        out->kind = WEFT_ABI_VALUE_INT;
        out->u64 = weft_abi_normalize_int(type->kind, raw);
        return WEFT_OK;
    }
    if (type->array_count == 1 &&
        (type->kind == WEFT_SIG_F32 || type->kind == WEFT_SIG_F64)) {
        size_t bytes = type->kind == WEFT_SIG_F32 ? 4u : 8u;
        unsigned char slot[8];
        uint64_t raw;
        uint64_t base = (uint64_t)(uintptr_t)ap->reg_save_area;
        if (ap->fp_offset + 16u <= WEFT_X64_VA_REG_SAVE_SIZE) {
            uint64_t addr;
            rc = va_add_offset(base, ap->fp_offset, &addr, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            rc = weft_frame_read_mem(view, addr, slot, 8, errbuf, errlen);
            if (rc != WEFT_OK)
                return rc;
            raw = read_le64(slot);
            ap->fp_offset += 16u;
        } else {
            rc = va_read_overflow_scalar(view, ap, bytes, 8, slot, errbuf,
                                         errlen);
            if (rc != WEFT_OK)
                return rc;
            raw = read_le64(slot);
        }
        out->kind = type->kind == WEFT_SIG_F32 ? WEFT_ABI_VALUE_F32
                                               : WEFT_ABI_VALUE_F64;
        out->u64 = type->kind == WEFT_SIG_F32 ? (raw & 0xFFFFFFFFULL) : raw;
        return WEFT_OK;
    }
    if (type->array_count == 1 && type->kind == WEFT_SIG_LONG_DOUBLE) {
        uint64_t addr;
        rc = va_align_overflow(ap, 16, &addr, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        rc = weft_frame_read_mem(view, addr, out->bytes, 16, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        out->kind = WEFT_ABI_VALUE_LONG_DOUBLE;
        return va_advance_overflow(ap, 16, errbuf, errlen);
    }

    rc = weft_x64_classify_type(type, &cls, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (cls.size == 0) {
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = 0;
        out->ptr = NULL;
        return WEFT_OK;
    }
    {
        int i;
        unsigned need_int = 0, need_sse = 0;
        for (i = 0; i < cls.num_eightbytes && i < 2; ++i) {
            if (cls.cls[i] == WEFT_X64_CLASS_X87 ||
                cls.cls[i] == WEFT_X64_CLASS_X87UP) {
                set_error(errbuf, errlen,
                          "va_arg: aggregate containing long double is "
                          "unsupported");
                return WEFT_ERR_UNSUPPORTED;
            }
            if (cls.cls[i] == WEFT_X64_CLASS_INTEGER)
                ++need_int;
            else if (cls.cls[i] == WEFT_X64_CLASS_SSE)
                ++need_sse;
        }
        if (weft_x64_class_passed_in_memory(&cls))
            return va_read_overflow_memory(view, ap, &cls, out,
                                           allocate_memory, errbuf, errlen);
        if (ap->gp_offset + (uint32_t)(need_int * 8u) >
                WEFT_X64_VA_GP_MAX * 8u ||
            ap->fp_offset + (uint32_t)(need_sse * 16u) >
                WEFT_X64_VA_REG_SAVE_SIZE) {
            return va_read_overflow_memory(view, ap, &cls, out,
                                           allocate_memory, errbuf, errlen);
        }
        {
            unsigned char tmp[16];
            uint64_t base = (uint64_t)(uintptr_t)ap->reg_save_area;
            memset(tmp, 0, sizeof(tmp));
            for (i = 0; i < cls.num_eightbytes && i < 2; ++i) {
                uint64_t eight = 0;
                if (cls.cls[i] == WEFT_X64_CLASS_INTEGER) {
                    uint64_t addr;
                    unsigned char slot[8];
                    rc = va_add_offset(base, ap->gp_offset, &addr, errbuf,
                                       errlen);
                    if (rc != WEFT_OK)
                        return rc;
                    rc = weft_frame_read_mem(view, addr, slot, 8, errbuf,
                                             errlen);
                    if (rc != WEFT_OK)
                        return rc;
                    eight = read_le64(slot);
                    ap->gp_offset += 8u;
                } else if (cls.cls[i] == WEFT_X64_CLASS_SSE) {
                    uint64_t addr;
                    unsigned char slot[8];
                    rc = va_add_offset(base, ap->fp_offset, &addr, errbuf,
                                       errlen);
                    if (rc != WEFT_OK)
                        return rc;
                    rc = weft_frame_read_mem(view, addr, slot, 8, errbuf,
                                             errlen);
                    if (rc != WEFT_OK)
                        return rc;
                    eight = read_le64(slot);
                    ap->fp_offset += 16u;
                } else {
                    continue;
                }
                write_le(tmp + (size_t)i * 8u, eight, 8);
            }
            return va_set_memory_value(out, tmp, cls.size, allocate_memory,
                                       errbuf, errlen);
        }
    }
}

void weft_frame_values_free(weft_abi_value *vals, size_t count)
{
    size_t i;
    if (vals == NULL)
        return;
    for (i = 0; i < count; i++) {
        if (vals[i].kind == WEFT_ABI_VALUE_MEMORY && vals[i].ptr != NULL)
            free((void *)vals[i].ptr);
    }
}
