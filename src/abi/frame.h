#ifndef WEFT_ABI_FRAME_H
#define WEFT_ABI_FRAME_H

#include <stddef.h>
#include <stdint.h>

#include "abi/classify.h"
#include "abi/vaargs.h"
#include "abi/weft_abi.h"
#include "sig/weft_sig.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Unified guest x86_64 frame memory/register accessors (task 4.4).
 *
 * The lightweight memory interface intentionally avoids a dependency from
 * src/abi to src/bridge; bridge/weft_bridge.h adapts weft_bridge_mem_ops to
 * this interface. When read/write are NULL, addresses are treated as directly
 * addressable host virtual addresses (shared address space) after basic
 * null/low-address/overflow checks.
 */
typedef struct weft_guest_mem_iface {
    void *user;
    int (*read)(void *user, uint64_t addr, void *dst, size_t len);
    int (*write)(void *user, uint64_t addr, const void *src, size_t len);
} weft_guest_mem_iface;

typedef struct weft_frame_view {
    /* Register cursors. For a reader, iregs/xmm hold the incoming values and
     * int_used/sse_used advance as arguments are consumed. */
    uint64_t iregs[6];   /* rdi, rsi, rdx, rcx, r8, r9 */
    uint64_t xmm[8][2];  /* xmm0..xmm7 */
    unsigned int int_used;
    unsigned int sse_used;

    /* Stack argument area: offset 0 is callee [rsp+8]. */
    uint64_t stack_addr;
    size_t stack_off;
    /* Optional guest stack bounds; 0 means unknown (direct mode still checks
     * null/low-address/address+length overflow). When memory hooks are absent,
     * direct A-tail va_list/reg_save/overflow reads are constrained to this
     * range whenever it is supplied. */
    uint64_t stack_lo;
    uint64_t stack_hi;
    /* Optional general guest address-space bounds for direct reads/writes
     * (e.g. sret may live in guest heap outside the stack). Zero means
     * unknown; strict isolation should supply mem hooks or these bounds. */
    uint64_t guest_lo;
    uint64_t guest_hi;

    weft_guest_mem_iface mem;
    int allow_va_list_ptr; /* map 'A' to pointer when reading fixed args */
    /* Legacy weft_x64_call_frame adapter: stack_lo/hi describe only the
     * stack-argument buffer (va_list backing storage in legacy unit tests may
     * live elsewhere on the host stack), so direct read_mem does not apply
     * stack bounds to arbitrary va_list pointers in that wrapper. */
    int stack_bounds_only_for_stack_args;
} weft_frame_view;

/* Shared integer normalization rules. */
uint64_t weft_abi_normalize_int(weft_sig_kind kind, uint64_t raw);
uint64_t weft_abi_register_int(weft_sig_kind kind, uint64_t raw);

/* Overflow-safe alignment helper: returns 0 on success, non-zero on
 * overflow. align == 0 leaves value unchanged. */
int weft_frame_align_up(size_t value, size_t align, size_t *out);

/* Aligned stack-slot writer for a contiguous stack buffer. Zero-fills the
 * rounded 8-byte slot, copies len bytes from src, and advances *cursor. */
int weft_frame_write_stack_buf(unsigned char *stack, size_t stack_size,
                               size_t *cursor, size_t align,
                               const void *src, size_t len,
                               char *errbuf, size_t errlen);

/* Guest memory accessors with address+length overflow and optional hook
 * bounds. Hook failures return WEFT_ERR_IO; invalid direct addresses return
 * WEFT_ERR_INVALID. */
int weft_frame_read_mem(const weft_frame_view *view, uint64_t addr,
                        void *dst, size_t len, char *errbuf, size_t errlen);
int weft_frame_write_mem_ops(const weft_guest_mem_iface *mem, uint64_t addr,
                             const void *src, size_t len,
                             char *errbuf, size_t errlen);
int weft_frame_write_mem(const weft_frame_view *view, uint64_t addr,
                         const void *src, size_t len,
                         char *errbuf, size_t errlen);

/* Compute and advance one x86_64 stack argument slot. Checks alignment,
 * stack_lo/stack_hi bounds when supplied, and address/size overflow. */
int weft_frame_stack_address(weft_frame_view *view, size_t align, size_t len,
                             uint64_t *out_addr, size_t *out_slot,
                             char *errbuf, size_t errlen);

/* Read an argument from a guest register/stack frame. When allocate_memory
 * is non-zero, MEMORY aggregate values are backed by a heap buffer owned by
 * the caller (release with weft_frame_values_free); otherwise <=16B register
 * aggregates use out->bytes and large direct-memory aggregates may point at
 * the guest address for legacy direct callers. */
int weft_frame_read_arg(weft_frame_view *view, const weft_sig_type *type,
                        weft_abi_value *out, int allocate_memory,
                        char *errbuf, size_t errlen);

/* x86_64 SysV va_list readers. weft_frame_va_read loads/validates the 24-byte
 * guest va_list structure through view memory accessors; weft_frame_va_arg
 * reads each register-save/overflow slot through the same accessors. The
 * legacy direct API reuses these with a view without memory hooks. */
int weft_va_list_x64_offsets_valid(uint32_t gp_offset, uint32_t fp_offset);

int weft_frame_va_read(const weft_frame_view *view, uint64_t ptr,
                       weft_va_list_x64 *ap, char *errbuf, size_t errlen);
int weft_frame_va_arg(weft_frame_view *view, weft_va_list_x64 *ap,
                      const weft_sig_type *type, weft_abi_value *out,
                      int allocate_memory, char *errbuf, size_t errlen);

/* Free MEMORY aggregate buffers owned by an array of values produced with
 * allocate_memory=1 (or by weft_bridge_unpack_args). */
void weft_frame_values_free(weft_abi_value *vals, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_ABI_FRAME_H */
