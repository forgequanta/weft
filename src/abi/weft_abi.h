#ifndef WEFT_ABI_H
#define WEFT_ABI_H

#include <stddef.h>
#include <stdint.h>

#include "weft_types.h"
#include "sig/weft_sig.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * x86_64 SysV type layout, aggregate/bitfield/packed layout and long double
 * conversion helpers. All functions are pure/thread-safe, never abort and
 * never print to stderr. Errors are returned as negative weft_status codes
 * (optionally with a human-readable message in errbuf).
 */

#define WEFT_ABI_MAX_FIELDS 256u

typedef struct weft_abi_type_info {
    size_t size;
    size_t align;
    int is_aggregate;
} weft_abi_type_info;

typedef struct weft_abi_field_layout {
    const weft_sig_type *type; /* points at source descriptor / signature AST */
    size_t offset;             /* byte offset of first byte of the field */
    size_t size;               /* bytes occupied (bitfield: bytes spanned) */
    size_t align;              /* effective field alignment */
    int is_bitfield;
    unsigned bit_width;        /* 0 for non-bitfields or zero-width bitfields */
    size_t bit_offset;         /* absolute bit offset from aggregate start */
    size_t storage_offset;     /* bitfield storage unit start; else == offset */
    size_t storage_size;       /* bitfield storage unit size; else == size */
} weft_abi_field_layout;

typedef struct weft_abi_struct_layout {
    size_t size;
    size_t align;
    int is_union;
    int packed;
    size_t field_count;
    weft_abi_field_layout *fields;
} weft_abi_struct_layout;

/* Extended field descriptor for packed / explicit-aligned / bitfield layouts.
 * NBL's H{}/U{} signature grammar does not express bitfields or attributes,
 * so callers describe them with this structure. */
typedef struct weft_abi_field_desc {
    weft_sig_type type;
    int is_bitfield;     /* if true, type must be an integer primitive */
    unsigned bit_width;  /* 0 with is_bitfield = zero-width barrier */
} weft_abi_field_desc;

typedef struct weft_abi_desc {
    int is_union;
    int packed;            /* align all fields to 1 and pack bitfields */
    size_t explicit_align; /* 0 = natural; otherwise power-of-two override */
    const weft_abi_field_desc *fields;
    size_t field_count;
} weft_abi_desc;

/*
 * Compute x86_64 SysV size/alignment for a parsed signature type (including
 * array_count repetition). VOID yields size 0 align 1. Struct/union layouts
 * come from the AST without packed/bitfield attributes. VAARGS is rejected
 * with WEFT_ERR_UNSUPPORTED.
 */
int weft_abi_layout_type(const weft_sig_type *type, weft_abi_type_info *out,
                         char *errbuf, size_t errlen);

/*
 * Compute a full aggregate layout from a descriptor (supports packed structs,
 * explicit struct alignment, bitfields, zero-width bitfield barriers and
 * unions). On success out->fields is heap-allocated and must be released with
 * weft_abi_struct_layout_free(). On failure *out is zeroed.
 */
int weft_abi_layout_desc(const weft_abi_desc *desc,
                         weft_abi_struct_layout *out,
                         char *errbuf, size_t errlen);

/*
 * Convenience wrapper: full layout for a sig-parsed H{}/U{} type (not
 * packed, no bitfields). Requires type->array_count == 1.
 */
int weft_abi_layout_struct(const weft_sig_type *type,
                           weft_abi_struct_layout *out,
                           char *errbuf, size_t errlen);

void weft_abi_struct_layout_free(weft_abi_struct_layout *layout);

/*
 * Bitfield helpers. Bit numbering is little-endian LSB-first across bytes.
 * Read sign-extends according to the underlying field type (I8/I16/I32/I64);
 * unsigned kinds are zero-extended. Write masks value to bit_width bits.
 * Bitfield read/write reject non-bitfield fields and widths above 64;
 * weft_abi_bitfield_mask returns UINT64_MAX for widths >= 64.
 */
uint64_t weft_abi_bitfield_mask(unsigned bit_width);

int weft_abi_bitfield_read(const void *base, size_t base_size,
                           const weft_abi_field_layout *field,
                           uint64_t *value, char *errbuf, size_t errlen);

int weft_abi_bitfield_write(void *base, size_t base_size,
                            const weft_abi_field_layout *field,
                            uint64_t value, char *errbuf, size_t errlen);

/*
 * Long double value conversion between x86_64 80-bit x87 extended (stored in
 * a 16-byte buffer, first 10 bytes meaningful, padding zeroed on output) and
 * LoongArch IEEE binary128 (16 bytes little-endian). Conversions are done by
 * numerical value (normalize, round-to-nearest-even, overflow to infinity,
 * underflow to subnormal/zero), not by raw byte copy.
 */
int weft_long_double_x87_to_binary128(const unsigned char x87[16],
                                      unsigned char binary128[16],
                                      char *errbuf, size_t errlen);

int weft_long_double_binary128_to_x87(const unsigned char binary128[16],
                                      unsigned char x87[16],
                                      char *errbuf, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_ABI_H */
