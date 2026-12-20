/* x86_64 SysV type layout, bitfield/packed layout, bitfield read/write and
 * long double x87 extended <-> IEEE binary128 conversion (task 3.2).
 *
 * Pure functions, no global mutable state, no abort(), no stderr output.
 */
#include "abi/weft_abi.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_error(char *errbuf, size_t errlen, int rc, const char *fmt, ...)
{
    (void)rc;
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
}

static int add_overflow_size(size_t a, size_t b, size_t *out)
{
    if (a > SIZE_MAX - b)
        return 1;
    *out = a + b;
    return 0;
}

static int mul_overflow_size(size_t a, size_t b, size_t *out)
{
    if (a != 0 && b > SIZE_MAX / a)
        return 1;
    *out = a * b;
    return 0;
}

static int align_up_size(size_t value, size_t align, size_t *out)
{
    size_t rem;

    if (align == 0)
        return 1;
    rem = value % align;
    if (rem == 0) {
        *out = value;
        return 0;
    }
    return add_overflow_size(value, align - rem, out);
}

static int is_power_of_two(size_t v)
{
    return v != 0 && (v & (v - 1)) == 0;
}

static int is_integer_bitfield_kind(weft_sig_kind kind)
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

static int compute_type_info(const weft_sig_type *type,
                             weft_abi_type_info *out,
                             char *errbuf, size_t errlen, unsigned depth)
{
    size_t base_size = 0;
    size_t align = 1;
    int agg = 0;
    int rc = WEFT_OK;

    if (type == NULL || out == NULL) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "layout: NULL type or output");
        return WEFT_ERR_INVALID;
    }
    if (type->array_count == 0) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "layout: array_count must be positive");
        return WEFT_ERR_INVALID;
    }
    if (depth > WEFT_SIG_MAX_DEPTH) {
        set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                  "layout: aggregate nesting exceeds maximum depth %u",
                  (unsigned)WEFT_SIG_MAX_DEPTH);
        return WEFT_ERR_UNSUPPORTED;
    }

    switch (type->kind) {
    case WEFT_SIG_VOID: base_size = 0; align = 1; break;
    case WEFT_SIG_U8: base_size = 1; align = 1; break;
    case WEFT_SIG_I8: base_size = 1; align = 1; break;
    case WEFT_SIG_U16: base_size = 2; align = 2; break;
    case WEFT_SIG_I16: base_size = 2; align = 2; break;
    case WEFT_SIG_U32: base_size = 4; align = 4; break;
    case WEFT_SIG_I32: base_size = 4; align = 4; break;
    case WEFT_SIG_U64: base_size = 8; align = 8; break;
    case WEFT_SIG_I64: base_size = 8; align = 8; break;
    case WEFT_SIG_PTR: base_size = 8; align = 8; break;
    case WEFT_SIG_F32: base_size = 4; align = 4; break;
    case WEFT_SIG_F64: base_size = 8; align = 8; break;
    case WEFT_SIG_LONG_DOUBLE: base_size = 16; align = 16; break;
    case WEFT_SIG_VA_LIST: base_size = 24; align = 8; break;
    case WEFT_SIG_VAARGS:
        set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                  "layout: variadic marker 'V' is not a data type");
        return WEFT_ERR_UNSUPPORTED;
    case WEFT_SIG_STRUCT:
    case WEFT_SIG_UNION: {
        size_t i;
        size_t cursor = 0;
        size_t max_size = 0;
        size_t max_align = 1;
        int is_union = type->kind == WEFT_SIG_UNION;

        agg = 1;
        if (type->field_count > 0 && type->fields == NULL) {
            set_error(errbuf, errlen, WEFT_ERR_INVALID,
                      "layout: aggregate has NULL fields pointer");
            return WEFT_ERR_INVALID;
        }
        for (i = 0; i < type->field_count; i++) {
            const weft_sig_type *ft = &type->fields[i].type;
            weft_abi_type_info fi;
            size_t off;

            if (ft->kind == WEFT_SIG_VOID || ft->kind == WEFT_SIG_VAARGS ||
                ft->kind == WEFT_SIG_VA_LIST) {
                set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                          "layout: %s is not a valid aggregate field type",
                          weft_sig_kind_name(ft->kind));
                return WEFT_ERR_UNSUPPORTED;
            }
            rc = compute_type_info(ft, &fi, errbuf, errlen, depth + 1);
            if (rc != WEFT_OK)
                return rc;

            if (fi.align > max_align)
                max_align = fi.align;
            if (is_union) {
                if (fi.size > max_size)
                    max_size = fi.size;
            } else {
                if (align_up_size(cursor, fi.align, &off) != 0 ||
                    add_overflow_size(off, fi.size, &cursor) != 0) {
                    set_error(errbuf, errlen, WEFT_ERR_INVALID,
                              "layout: aggregate size overflow");
                    return WEFT_ERR_INVALID;
                }
            }
        }
        if (is_union) {
            if (align_up_size(max_size, max_align, &base_size) != 0) {
                set_error(errbuf, errlen, WEFT_ERR_INVALID,
                          "layout: union size overflow");
                return WEFT_ERR_INVALID;
            }
        } else {
            if (align_up_size(cursor, max_align, &base_size) != 0) {
                set_error(errbuf, errlen, WEFT_ERR_INVALID,
                          "layout: struct size overflow");
                return WEFT_ERR_INVALID;
            }
        }
        align = max_align;
        break;
    }
    default:
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "layout: unknown type kind %d", (int)type->kind);
        return WEFT_ERR_INVALID;
    }

    {
        size_t total;
        if (mul_overflow_size(base_size, (size_t)type->array_count, &total) != 0) {
            set_error(errbuf, errlen, WEFT_ERR_INVALID,
                      "layout: array size overflow");
            return WEFT_ERR_INVALID;
        }
        out->size = total;
        out->align = align;
        out->is_aggregate = agg;
    }
    return WEFT_OK;
}

int weft_abi_layout_type(const weft_sig_type *type, weft_abi_type_info *out,
                         char *errbuf, size_t errlen)
{
    return compute_type_info(type, out, errbuf, errlen, 0);
}

int weft_abi_layout_desc(const weft_abi_desc *desc,
                         weft_abi_struct_layout *out,
                         char *errbuf, size_t errlen)
{
    size_t i;
    size_t bitpos = 0;
    size_t struct_align = 1;
    size_t union_size = 0;
    weft_abi_field_layout *layouts = NULL;
    int rc = WEFT_OK;

    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (desc == NULL || out == NULL) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "layout: NULL descriptor or output");
        return WEFT_ERR_INVALID;
    }
    if (desc->field_count > WEFT_ABI_MAX_FIELDS) {
        set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                  "layout: too many fields (%zu, max %u)",
                  desc->field_count, (unsigned)WEFT_ABI_MAX_FIELDS);
        return WEFT_ERR_UNSUPPORTED;
    }
    if (desc->field_count > 0 && desc->fields == NULL) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "layout: NULL fields pointer with non-zero field_count");
        return WEFT_ERR_INVALID;
    }
    if (desc->explicit_align != 0 && !is_power_of_two(desc->explicit_align)) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "layout: explicit alignment %zu is not a power of two",
                  desc->explicit_align);
        return WEFT_ERR_INVALID;
    }

    if (desc->field_count > 0) {
        layouts = (weft_abi_field_layout *)calloc(desc->field_count,
                                                  sizeof(*layouts));
        if (layouts == NULL) {
            set_error(errbuf, errlen, WEFT_ERR_NOMEM,
                      "layout: out of memory allocating field layouts");
            return WEFT_ERR_NOMEM;
        }
    }

    for (i = 0; i < desc->field_count; i++) {
        const weft_abi_field_desc *fd = &desc->fields[i];
        const weft_sig_type *ft = &fd->type;
        weft_abi_type_info fi;
        weft_abi_field_layout *fl = &layouts[i];

        if (ft->kind == WEFT_SIG_VOID || ft->kind == WEFT_SIG_VAARGS ||
            ft->kind == WEFT_SIG_VA_LIST) {
            set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                      "layout: %s is not a valid aggregate field type",
                      weft_sig_kind_name(ft->kind));
            rc = WEFT_ERR_UNSUPPORTED;
            goto fail;
        }
        rc = compute_type_info(ft, &fi, errbuf, errlen, 1);
        if (rc != WEFT_OK)
            goto fail;

        fl->type = ft;
        fl->align = desc->packed ? 1 : fi.align;

        if (fd->is_bitfield) {
            size_t unit_bits;
            size_t unit_size;
            size_t unit_align;

            if (!is_integer_bitfield_kind(ft->kind) ||
                ft->array_count != 1) {
                set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                          "layout: unsupported bit-field type '%s' (count %u)",
                          weft_sig_kind_name(ft->kind), ft->array_count);
                rc = WEFT_ERR_UNSUPPORTED;
                goto fail;
            }
            if (fi.size == 0) {
                set_error(errbuf, errlen, WEFT_ERR_INVALID,
                          "layout: zero-sized bit-field type");
                rc = WEFT_ERR_INVALID;
                goto fail;
            }
            unit_size = fi.size;
            unit_align = fi.align;
            unit_bits = unit_size * 8u;
            if (fd->bit_width > unit_bits) {
                set_error(errbuf, errlen, WEFT_ERR_SIGNATURE,
                          "layout: bit-field width %u exceeds underlying type width %zu",
                          fd->bit_width, unit_bits);
                rc = WEFT_ERR_SIGNATURE;
                goto fail;
            }
            fl->is_bitfield = 1;
            fl->bit_width = fd->bit_width;
            fl->storage_size = unit_size;

            if (fd->bit_width == 0) {
                if (desc->is_union) {
                    /* Zero-width bit-fields are layout barriers in structs but
                     * do not contribute size or alignment to a union. */
                    fl->offset = 0;
                    fl->bit_offset = 0;
                    fl->size = 0;
                    fl->align = 1;
                    fl->storage_offset = 0;
                    fl->storage_size = 0;
                    continue;
                }
                {
                    size_t aligned;
                    /* Zero-width barrier: advance to underlying storage
                     * boundary, do not contribute to aggregate alignment. */
                    if (align_up_size(bitpos, unit_bits, &aligned) != 0) {
                        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                                  "layout: bit-field offset overflow");
                        rc = WEFT_ERR_INVALID;
                        goto fail;
                    }
                    bitpos = aligned;
                    fl->bit_offset = bitpos;
                    fl->offset = bitpos / 8u;
                    fl->size = 0;
                    fl->align = 1;
                    fl->storage_offset = (bitpos / unit_bits) * unit_size;
                    continue;
                }
            }

            if (desc->is_union) {
                fl->offset = 0;
                fl->bit_offset = 0;
                fl->size = ((size_t)fd->bit_width + 7u) / 8u;
                fl->storage_offset = 0;
                if (!desc->packed) {
                    if (unit_align > struct_align)
                        struct_align = unit_align;
                    if (unit_size > union_size)
                        union_size = unit_size;
                    fl->align = unit_align;
                } else {
                    size_t actual = ((size_t)fd->bit_width + 7u) / 8u;
                    fl->align = 1;
                    /* A packed union of bit-fields occupies only the bytes
                     * actually needed by the widest bit-field, not the full
                     * underlying storage unit. */
                    if (actual > union_size)
                        union_size = actual;
                }
                continue;
            }

            if (desc->packed) {
                fl->bit_offset = bitpos;
                fl->offset = bitpos / 8u;
                fl->size = ((bitpos % 8u) + (size_t)fd->bit_width + 7u) / 8u;
                fl->align = 1;
                fl->storage_offset = fl->offset;
                if (add_overflow_size(bitpos, (size_t)fd->bit_width, &bitpos) != 0) {
                    set_error(errbuf, errlen, WEFT_ERR_INVALID,
                              "layout: bit-field offset overflow");
                    rc = WEFT_ERR_INVALID;
                    goto fail;
                }
            } else {
                size_t rem = bitpos % unit_bits;
                if (rem + (size_t)fd->bit_width > unit_bits) {
                    size_t aligned;
                    if (align_up_size(bitpos, unit_bits, &aligned) != 0) {
                        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                                  "layout: bit-field alignment overflow");
                        rc = WEFT_ERR_INVALID;
                        goto fail;
                    }
                    bitpos = aligned;
                }
                fl->bit_offset = bitpos;
                fl->offset = bitpos / 8u;
                fl->size = ((bitpos % 8u) + (size_t)fd->bit_width + 7u) / 8u;
                fl->align = unit_align;
                fl->storage_offset = (bitpos / unit_bits) * unit_size;
                if (unit_align > struct_align)
                    struct_align = unit_align;
                if (add_overflow_size(bitpos, (size_t)fd->bit_width, &bitpos) != 0) {
                    set_error(errbuf, errlen, WEFT_ERR_INVALID,
                              "layout: bit-field offset overflow");
                    rc = WEFT_ERR_INVALID;
                    goto fail;
                }
            }
            continue;
        }

        /* Normal (non-bitfield) member. */
        fl->is_bitfield = 0;
        fl->bit_width = 0;
        fl->storage_size = fi.size;
        fl->size = fi.size;
        if (desc->is_union) {
            fl->offset = 0;
            fl->bit_offset = 0;
            fl->storage_offset = 0;
            if (fi.size > union_size)
                union_size = fi.size;
            if (!desc->packed && fi.align > struct_align)
                struct_align = fi.align;
            continue;
        }
        {
            size_t start_byte = bitpos / 8u + ((bitpos % 8u) != 0 ? 1u : 0u);
            size_t off;
            size_t end_bits;

            if (align_up_size(start_byte, fl->align, &off) != 0) {
                set_error(errbuf, errlen, WEFT_ERR_INVALID,
                          "layout: field offset overflow");
                rc = WEFT_ERR_INVALID;
                goto fail;
            }
            fl->offset = off;
            fl->bit_offset = off * 8u;
            fl->storage_offset = off;
            if (fl->align > struct_align)
                struct_align = fl->align;
            if (add_overflow_size(off, fi.size, &end_bits) != 0 ||
                mul_overflow_size(end_bits, 8u, &bitpos) != 0) {
                set_error(errbuf, errlen, WEFT_ERR_INVALID,
                          "layout: struct size overflow");
                rc = WEFT_ERR_INVALID;
                goto fail;
            }
        }
    }

    if (desc->explicit_align != 0 && desc->explicit_align > struct_align)
        struct_align = desc->explicit_align;

    {
        size_t raw_size;
        size_t final_size;

        if (desc->is_union) {
            raw_size = union_size;
        } else {
            raw_size = bitpos / 8u + ((bitpos % 8u) != 0 ? 1u : 0u);
        }
        if (align_up_size(raw_size, struct_align, &final_size) != 0) {
            set_error(errbuf, errlen, WEFT_ERR_INVALID,
                      "layout: final aggregate size overflow");
            rc = WEFT_ERR_INVALID;
            goto fail;
        }
        out->size = final_size;
        out->align = struct_align;
        out->is_union = desc->is_union ? 1 : 0;
        out->packed = desc->packed ? 1 : 0;
        out->field_count = desc->field_count;
        out->fields = layouts;
    }
    return WEFT_OK;

fail:
    free(layouts);
    memset(out, 0, sizeof(*out));
    return rc;
}

int weft_abi_layout_struct(const weft_sig_type *type,
                           weft_abi_struct_layout *out,
                           char *errbuf, size_t errlen)
{
    weft_abi_field_desc *fields = NULL;
    weft_abi_desc desc;
    size_t i;
    int rc;

    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (type == NULL || out == NULL) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "layout: NULL type or output");
        return WEFT_ERR_INVALID;
    }
    if (type->kind != WEFT_SIG_STRUCT && type->kind != WEFT_SIG_UNION) {
        set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                  "layout: '%s' is not a struct or union",
                  weft_sig_kind_name(type->kind));
        return WEFT_ERR_UNSUPPORTED;
    }
    if (type->array_count != 1) {
        set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                  "layout: layout_struct requires array_count == 1");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (type->field_count > WEFT_ABI_MAX_FIELDS) {
        set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                  "layout: too many fields");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (type->field_count > 0) {
        if (type->fields == NULL) {
            set_error(errbuf, errlen, WEFT_ERR_INVALID,
                      "layout: aggregate has NULL fields pointer");
            return WEFT_ERR_INVALID;
        }
        fields = (weft_abi_field_desc *)calloc(type->field_count,
                                               sizeof(*fields));
        if (fields == NULL) {
            set_error(errbuf, errlen, WEFT_ERR_NOMEM,
                      "layout: out of memory allocating descriptors");
            return WEFT_ERR_NOMEM;
        }
        for (i = 0; i < type->field_count; i++)
            fields[i].type = type->fields[i].type;
    }
    memset(&desc, 0, sizeof(desc));
    desc.is_union = type->kind == WEFT_SIG_UNION;
    desc.fields = fields;
    desc.field_count = type->field_count;
    rc = weft_abi_layout_desc(&desc, out, errbuf, errlen);
    if (rc == WEFT_OK) {
        /* Point field types at the caller's AST rather than the temporary
         * descriptor copies we are about to free. */
        for (i = 0; i < out->field_count; i++)
            out->fields[i].type = &type->fields[i].type;
    }
    free(fields);
    return rc;
}

void weft_abi_struct_layout_free(weft_abi_struct_layout *layout)
{
    if (layout == NULL)
        return;
    free(layout->fields);
    memset(layout, 0, sizeof(*layout));
}

/* ---- Bitfield helpers ---- */

uint64_t weft_abi_bitfield_mask(unsigned bit_width)
{
    if (bit_width == 0)
        return 0;
    if (bit_width >= 64)
        return UINT64_MAX;
    return ((uint64_t)1 << bit_width) - 1;
}

static int bitfield_bounds(const void *base, size_t base_size,
                           const weft_abi_field_layout *field,
                           size_t *need_bytes, char *errbuf, size_t errlen)
{
    size_t last_bit;
    size_t bytes;

    if (base == NULL || field == NULL) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "bitfield: NULL buffer or field");
        return WEFT_ERR_INVALID;
    }
    if (!field->is_bitfield || field->bit_width == 0) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "bitfield: field is not a non-zero-width bit-field");
        return WEFT_ERR_INVALID;
    }
    if (field->bit_width > 64) {
        set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                  "bitfield: width %u exceeds 64 bits", field->bit_width);
        return WEFT_ERR_UNSUPPORTED;
    }
    if (field->type == NULL) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "bitfield: field has NULL type");
        return WEFT_ERR_INVALID;
    }
    if (add_overflow_size(field->bit_offset, field->bit_width - 1u,
                          &last_bit) != 0) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "bitfield: bit range overflow");
        return WEFT_ERR_INVALID;
    }
    bytes = last_bit / 8u + 1u;
    if (bytes > base_size) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "bitfield: buffer size %zu too small (need %zu bytes)",
                  base_size, bytes);
        return WEFT_ERR_INVALID;
    }
    *need_bytes = bytes;
    return WEFT_OK;
}

int weft_abi_bitfield_read(const void *base, size_t base_size,
                           const weft_abi_field_layout *field,
                           uint64_t *value, char *errbuf, size_t errlen)
{
    const unsigned char *buf = (const unsigned char *)base;
    uint64_t raw = 0;
    unsigned i;
    size_t need;
    int rc;

    if (value == NULL) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "bitfield: NULL value output");
        return WEFT_ERR_INVALID;
    }
    *value = 0;
    rc = bitfield_bounds(base, base_size, field, &need, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    (void)need;

    for (i = 0; i < field->bit_width; i++) {
        size_t b = field->bit_offset + i;
        if ((buf[b / 8u] >> (b % 8u)) & 1u)
            raw |= (uint64_t)1 << i;
    }
    if (is_signed_kind(field->type->kind) && field->bit_width < 64) {
        uint64_t sign_bit = (uint64_t)1 << (field->bit_width - 1u);
        if (raw & sign_bit)
            raw |= ~weft_abi_bitfield_mask(field->bit_width);
    }
    *value = raw;
    return WEFT_OK;
}

int weft_abi_bitfield_write(void *base, size_t base_size,
                            const weft_abi_field_layout *field,
                            uint64_t value, char *errbuf, size_t errlen)
{
    unsigned char *buf = (unsigned char *)base;
    uint64_t masked;
    unsigned i;
    size_t need;
    int rc;

    rc = bitfield_bounds(base, base_size, field, &need, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    (void)need;

    masked = value & weft_abi_bitfield_mask(field->bit_width);
    for (i = 0; i < field->bit_width; i++) {
        size_t b = field->bit_offset + i;
        unsigned char bit = (unsigned char)(1u << (b % 8u));
        if ((masked >> i) & 1u)
            buf[b / 8u] |= bit;
        else
            buf[b / 8u] &= (unsigned char)~bit;
    }
    return WEFT_OK;
}

/* ---- long double conversion ---- */

static uint64_t read_le64(const unsigned char *b)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; i--)
        v = (v << 8) | b[i];
    return v;
}

static void write_le64(unsigned char *b, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++) {
        b[i] = (unsigned char)(v & 0xFFu);
        v >>= 8;
    }
}

static void write_bin128(unsigned char out[16], uint16_t sign_exp,
                         __uint128_t frac)
{
    uint64_t lo = (uint64_t)frac;
    uint64_t hi = (uint64_t)(frac >> 64) & 0x0000FFFFFFFFFFFFULL;
    write_le64(out, lo);
    write_le64(out + 8, hi | ((uint64_t)sign_exp << 48));
}

static void write_x87(unsigned char out[16], uint16_t expword, uint64_t sig)
{
    memset(out, 0, 16);
    write_le64(out, sig);
    out[8] = (unsigned char)(expword & 0xFFu);
    out[9] = (unsigned char)(expword >> 8);
}

static int msb64(uint64_t v)
{
    int b = -1;
    while (v != 0) {
        b++;
        v >>= 1;
    }
    return b;
}

static __uint128_t round_shift_right(__uint128_t v, unsigned shift)
{
    __uint128_t q, rem, mask, half;

    if (shift == 0)
        return v;
    if (shift >= 128)
        return 0;
    q = v >> shift;
    mask = (((__uint128_t)1) << shift) - 1;
    rem = v & mask;
    half = ((__uint128_t)1) << (shift - 1);
    if (rem > half || (rem == half && (q & 1)))
        q++;
    return q;
}

int weft_long_double_x87_to_binary128(const unsigned char x87[16],
                                      unsigned char binary128[16],
                                      char *errbuf, size_t errlen)
{
    uint64_t sig;
    uint16_t word, sign, exp;
    int b, e2, top_exp;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (x87 == NULL || binary128 == NULL) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "long double: NULL conversion buffer");
        return WEFT_ERR_INVALID;
    }

    sig = read_le64(x87);
    word = (uint16_t)(x87[8] | ((uint16_t)x87[9] << 8));
    sign = (uint16_t)((word >> 15) & 1u);
    exp = (uint16_t)(word & 0x7FFFu);

    if (exp == 0x7FFFu) {
        uint64_t frac = sig & 0x7FFFFFFFFFFFFFFFULL;
        if (frac == 0 && ((sig >> 63) & 1u)) {
            /* Infinity */
            write_bin128(binary128,
                         (uint16_t)((sign << 15) | 0x7FFFu), 0);
        } else {
            /* NaN: quiet bit lives at bit 62 of the x87 significand and
             * maps to bit 111 of the binary128 fraction. */
            __uint128_t frac128;
            if (frac == 0)
                frac = 1ULL << 62;
            frac128 = ((__uint128_t)frac) << 49;
            frac128 &= ((((__uint128_t)1) << 112) - 1);
            if (frac128 == 0)
                frac128 = ((__uint128_t)1) << 111;
            write_bin128(binary128,
                         (uint16_t)((sign << 15) | 0x7FFFu), frac128);
        }
        return WEFT_OK;
    }

    if (sig == 0) {
        /* +0 or -0 (also handles exp==0 and any exp with zero sig as zero). */
        write_bin128(binary128, (uint16_t)(sign << 15), 0);
        return WEFT_OK;
    }

    b = msb64(sig);
    if (exp == 0)
        e2 = -16445; /* -16382 - 63 */
    else
        e2 = (int)exp - 16383 - 63;
    top_exp = b + e2;

    if (top_exp >= -16382) {
        int out_exp = top_exp + 16383;
        unsigned shift = (unsigned)(112 - b);
        __uint128_t s = ((__uint128_t)sig) << shift;
        __uint128_t frac = s & ((((__uint128_t)1) << 112) - 1);
        uint16_t out_word = (uint16_t)((sign << 15) | (uint16_t)out_exp);
        write_bin128(binary128, out_word, frac);
    } else {
        int shift = 16494 + e2;
        __uint128_t frac;
        uint16_t out_word = (uint16_t)(sign << 15);
        if (shift < 0 || shift >= 128) {
            set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                      "long double: cannot represent x87 value in binary128");
            return WEFT_ERR_UNSUPPORTED;
        }
        frac = ((__uint128_t)sig) << (unsigned)shift;
        frac &= ((((__uint128_t)1) << 112) - 1);
        write_bin128(binary128, out_word, frac);
    }
    return WEFT_OK;
}

int weft_long_double_binary128_to_x87(const unsigned char binary128[16],
                                      unsigned char x87[16],
                                      char *errbuf, size_t errlen)
{
    uint16_t word, sign, exp;
    uint64_t lo, hi;
    __uint128_t frac, m;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (binary128 == NULL || x87 == NULL) {
        set_error(errbuf, errlen, WEFT_ERR_INVALID,
                  "long double: NULL conversion buffer");
        return WEFT_ERR_INVALID;
    }

    word = (uint16_t)(binary128[14] | ((uint16_t)binary128[15] << 8));
    sign = (uint16_t)((word >> 15) & 1u);
    exp = (uint16_t)(word & 0x7FFFu);
    lo = read_le64(binary128);
    hi = read_le64(binary128 + 8) & 0x0000FFFFFFFFFFFFULL;
    frac = (((__uint128_t)hi) << 64) | lo;

    if (exp == 0x7FFFu) {
        if (frac == 0) {
            write_x87(x87, (uint16_t)((sign << 15) | 0x7FFFu),
                      0x8000000000000000ULL);
        } else {
            /* Map binary128 quiet (fraction bit 111) to x87 bit 62 and keep
             * payload bits 110..49 in bits 61..0. Never force quiet: sNaN must
             * stay signaling, and qNaN/payload must round-trip symmetrically. */
            int quiet = (int)((frac >> 111) & 1);
            uint64_t payload = (uint64_t)(frac >> 49) & 0x3FFFFFFFFFFFFFFFULL;
            uint64_t sig = 0x8000000000000000ULL |
                           ((uint64_t)quiet << 62) | payload;
            /* Fold any discarded low 49 payload bits into a sticky bit, and
             * keep a sticky payload bit if the high payload was empty so a
             * signaling NaN cannot degenerate into infinity. */
            if ((frac & ((((__uint128_t)1) << 49) - 1)) != 0)
                sig |= 1ULL;
            if ((sig & 0x7FFFFFFFFFFFFFFFULL) == 0)
                sig |= 1ULL;
            write_x87(x87, (uint16_t)((sign << 15) | 0x7FFFu), sig);
        }
        return WEFT_OK;
    }

    if (exp == 0 && frac == 0) {
        write_x87(x87, (uint16_t)(sign << 15), 0);
        return WEFT_OK;
    }

    if (exp == 0) {
        /* Binary128 subnormal: quantum 2^-16494, x87 subnormal quantum is
         * 2^-16445, so divide the 112-bit fraction by 2^49 with rounding. */
        __uint128_t q = round_shift_right(frac, 49);
        if (q == 0) {
            write_x87(x87, (uint16_t)(sign << 15), 0);
        } else if (q == (((__uint128_t)1) << 63)) {
            /* Rounded up to minimum normal. */
            write_x87(x87, (uint16_t)((sign << 15) | 1u),
                      0x8000000000000000ULL);
        } else {
            write_x87(x87, (uint16_t)(sign << 15), (uint64_t)q);
        }
        return WEFT_OK;
    }

    /* Normal binary128 value: keep top 64 bits of the 113-bit significand. */
    m = (((__uint128_t)1) << 112) | frac;
    {
        __uint128_t q = round_shift_right(m, 49);
        uint16_t out_exp = exp;

        if (q >= (((__uint128_t)1) << 64)) {
            q >>= 1;
            out_exp++;
        }
        if (out_exp >= 0x7FFFu) {
            write_x87(x87, (uint16_t)((sign << 15) | 0x7FFFu),
                      0x8000000000000000ULL);
        } else if (q < (((__uint128_t)1) << 63)) {
            /* Defensive: should not happen for a normal input. */
            set_error(errbuf, errlen, WEFT_ERR_UNSUPPORTED,
                      "long double: internal normal significand underflow");
            return WEFT_ERR_UNSUPPORTED;
        } else {
            write_x87(x87, (uint16_t)((sign << 15) | (out_exp & 0x7FFFu)),
                      (uint64_t)q);
        }
    }
    return WEFT_OK;
}
