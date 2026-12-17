#ifndef WEFT_ABI_CLASSIFY_H
#define WEFT_ABI_CLASSIFY_H

#include <stddef.h>
#include <stdint.h>

#include "weft_types.h"
#include "sig/weft_sig.h"
#include "abi/weft_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * x86_64 System V ABI classification and register/stack marshalling.
 * Pure functions, no global mutable state, no abort(), no stderr output.
 */

typedef enum weft_x64_class {
    WEFT_X64_CLASS_NO_CLASS = 0,
    WEFT_X64_CLASS_INTEGER,
    WEFT_X64_CLASS_SSE,
    WEFT_X64_CLASS_X87,
    WEFT_X64_CLASS_X87UP,
    WEFT_X64_CLASS_MEMORY
} weft_x64_class;

typedef struct weft_x64_type_class {
    size_t size;
    size_t align;
    weft_sig_kind kind;
    int is_aggregate;
    int is_void;
    int is_memory;        /* class MEMORY (hidden sret for returns) */
    int num_eightbytes;   /* 0..2 */
    weft_x64_class cls[2];
} weft_x64_type_class;

/* Classify a parsed signature type. VAARGS is rejected as unsupported. */
int weft_x64_classify_type(const weft_sig_type *type,
                           weft_x64_type_class *out,
                           char *errbuf, size_t errlen);

/* Classify an aggregate from a 3.2 layout (supports bitfields, packed,
 * explicit alignment and unions as described by the layout). */
int weft_x64_classify_layout(const weft_abi_struct_layout *layout,
                             weft_x64_type_class *out,
                             char *errbuf, size_t errlen);

/* True when the argument must be passed in memory (MEMORY, X87/X87UP). */
int weft_x64_class_passed_in_memory(const weft_x64_type_class *cls);

const char *weft_x64_class_name(weft_x64_class cls);

typedef enum weft_abi_value_kind {
    WEFT_ABI_VALUE_VOID = 0,
    WEFT_ABI_VALUE_INT,         /* integer/pointer/bool in u64 */
    WEFT_ABI_VALUE_F32,         /* IEEE-754 float bits in low 32 bits of u64 */
    WEFT_ABI_VALUE_F64,         /* IEEE-754 double bits in u64 */
    WEFT_ABI_VALUE_LONG_DOUBLE, /* raw x87 extended bytes in bytes[16] */
    WEFT_ABI_VALUE_MEMORY       /* aggregate bytes at ptr/size, or bytes[16] return */
} weft_abi_value_kind;

typedef struct weft_abi_value {
    weft_abi_value_kind kind;
    uint64_t u64;
    const void *ptr;
    size_t size;
    unsigned char bytes[16];
} weft_abi_value;

/*
 * Mock x86_64 call frame. `stack` points at the stack argument area whose
 * offset 0 is 16-byte aligned (i.e. at callee entry it is [rsp+8]).
 * `stack_used` is the argument bytes used rounded to 8; callers should
 * reserve weft_x64_stack_alloc_size() bytes and keep RSP 16-byte aligned
 * before the call (entry RSP % 16 == 8).
 */
typedef struct weft_x64_call_frame {
    uint64_t iregs[6];          /* rdi, rsi, rdx, rcx, r8, r9 */
    uint64_t xmm[8][2];         /* xmm0..xmm7: [0]=low64, [1]=high64 */
    unsigned char *stack;
    size_t stack_size;
    size_t stack_used;
    unsigned int sse_regs_used; /* number of xmm regs consumed (AL) */
    uint64_t rax, rdx;          /* request AL in rax for variadic calls; return */
    uint64_t xmm_ret[2][2];     /* xmm0, xmm1 return values */
    unsigned char x87_ret[16];  /* raw x87 return value (long double D) */
    void *sret;
    size_t sret_size;
    int sret_used;
} weft_x64_call_frame;

/*
 * Pack all fixed arguments of `sig` into `frame` using x86_64 SysV rules.
 * If the return type is MEMORY (e.g. >16 bytes), a hidden sret pointer is
 * placed in the first integer argument register (rdi) and sret_buf/sret_size
 * must be non-NULL/large enough. For variadic signatures, frame->rax is set
 * to the number of SSE registers used (AL value). The caller should
 * zero-init the frame, set frame.stack/stack_size, and may pre-set sret
 * fields only through the sret_buf/sret_size arguments.
 */
int weft_x64_pack_call(const weft_sig_parsed *sig,
                       const weft_abi_value *args,
                       void *sret_buf, size_t sret_size,
                       weft_x64_call_frame *frame,
                       char *errbuf, size_t errlen);

/*
 * Unpack the return value according to ret_type into *out.
 *  - INTEGER scalar: kind INT, u64 sign/zero-extended to 64 bits.
 *  - F32/F64: kind F32/F64, bits in u64.
 *  - LONG_DOUBLE: kind LONG_DOUBLE, raw x87 bytes in bytes[16].
 *  - Aggregate <=16B: kind MEMORY, memory image in bytes[16], size set.
 *  - Aggregate >16B (sret): kind MEMORY, ptr = frame->sret, size set.
 *  - Empty aggregate: kind MEMORY, size 0, ptr NULL.
 */
int weft_x64_unpack_return(const weft_sig_type *ret_type,
                           const weft_x64_call_frame *frame,
                           weft_abi_value *out,
                           char *errbuf, size_t errlen);

/* Stack allocation size rounded up to 16 bytes (RSP alignment). */
size_t weft_x64_stack_alloc_size(const weft_x64_call_frame *frame);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_ABI_CLASSIFY_H */
