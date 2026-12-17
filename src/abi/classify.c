/* x86_64 System V ABI eightbyte classification (task 3.3). */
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

static weft_x64_class merge_class(weft_x64_class a, weft_x64_class b)
{
    if (a == WEFT_X64_CLASS_NO_CLASS)
        return b;
    if (b == WEFT_X64_CLASS_NO_CLASS)
        return a;
    if (a == b)
        return a;
    if (a == WEFT_X64_CLASS_MEMORY || b == WEFT_X64_CLASS_MEMORY)
        return WEFT_X64_CLASS_MEMORY;
    if (a == WEFT_X64_CLASS_X87 || b == WEFT_X64_CLASS_X87 ||
        a == WEFT_X64_CLASS_X87UP || b == WEFT_X64_CLASS_X87UP)
        return WEFT_X64_CLASS_MEMORY;
    if (a == WEFT_X64_CLASS_INTEGER || b == WEFT_X64_CLASS_INTEGER)
        return WEFT_X64_CLASS_INTEGER;
    if (a == WEFT_X64_CLASS_SSE && b == WEFT_X64_CLASS_SSE)
        return WEFT_X64_CLASS_SSE;
    return WEFT_X64_CLASS_MEMORY;
}

static void mark_range(weft_x64_class classes[2], size_t offset, size_t size,
                       weft_x64_class cls, int *force_memory)
{
    size_t start, end, i;

    if (size == 0)
        return;
    start = offset / 8u;
    end = (offset + size - 1u) / 8u;
    for (i = start; i <= end; i++) {
        if (i >= 2) {
            *force_memory = 1;
        } else {
            classes[i] = merge_class(classes[i], cls);
        }
    }
}

static int classify_node(const weft_sig_type *type, size_t base_offset,
                         weft_x64_class classes[2], int *force_memory,
                         char *errbuf, size_t errlen, unsigned depth);

static int classify_struct_type(const weft_sig_type *type, size_t base_offset,
                                weft_x64_class classes[2], int *force_memory,
                                char *errbuf, size_t errlen, unsigned depth)
{
    weft_abi_struct_layout lay;
    size_t i;
    int rc;

    memset(&lay, 0, sizeof(lay));
    rc = weft_abi_layout_struct(type, &lay, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    for (i = 0; i < lay.field_count; i++) {
        const weft_abi_field_layout *f = &lay.fields[i];
        if (f->is_bitfield) {
            size_t bit_start, bit_end, b0, b1;
            if (f->bit_width == 0)
                continue;
            if (f->bit_offset > SIZE_MAX - f->bit_width) {
                set_error(errbuf, errlen, "classify: bitfield offset overflow");
                weft_abi_struct_layout_free(&lay);
                return WEFT_ERR_INVALID;
            }
            bit_start = base_offset * 8u + f->bit_offset;
            bit_end = bit_start + f->bit_width - 1u;
            b0 = bit_start / 8u;
            b1 = bit_end / 8u;
            mark_range(classes, b0, b1 - b0 + 1u, WEFT_X64_CLASS_INTEGER,
                       force_memory);
        } else {
            rc = classify_node(f->type, base_offset + f->offset, classes,
                               force_memory, errbuf, errlen, depth + 1u);
            if (rc != WEFT_OK) {
                weft_abi_struct_layout_free(&lay);
                return rc;
            }
        }
    }
    weft_abi_struct_layout_free(&lay);
    return WEFT_OK;
}

static int classify_node(const weft_sig_type *type, size_t base_offset,
                         weft_x64_class classes[2], int *force_memory,
                         char *errbuf, size_t errlen, unsigned depth)
{
    weft_abi_type_info info;
    int rc;

    if (type == NULL) {
        set_error(errbuf, errlen, "classify: NULL type");
        return WEFT_ERR_INVALID;
    }
    if (type->array_count == 0) {
        set_error(errbuf, errlen, "classify: array_count must be positive");
        return WEFT_ERR_INVALID;
    }
    if (depth > WEFT_SIG_MAX_DEPTH) {
        set_error(errbuf, errlen, "classify: nesting exceeds maximum depth");
        return WEFT_ERR_UNSUPPORTED;
    }

    /* Arrays (and repetition counts): classify each element in place. */
    if (type->array_count > 1) {
        weft_sig_type elem = *type;
        weft_abi_type_info ei;
        size_t k;

        elem.array_count = 1;
        rc = weft_abi_layout_type(&elem, &ei, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        if (ei.size == 0)
            return WEFT_OK;
        for (k = 0; k < (size_t)type->array_count; k++) {
            size_t off;
            if (k != 0 && ei.size > SIZE_MAX / k) {
                set_error(errbuf, errlen, "classify: array offset overflow");
                return WEFT_ERR_INVALID;
            }
            off = k * ei.size;
            if (base_offset > SIZE_MAX - off) {
                set_error(errbuf, errlen, "classify: array offset overflow");
                return WEFT_ERR_INVALID;
            }
            rc = classify_node(&elem, base_offset + off, classes,
                               force_memory, errbuf, errlen, depth + 1u);
            if (rc != WEFT_OK)
                return rc;
        }
        return WEFT_OK;
    }

    if (type->kind == WEFT_SIG_STRUCT || type->kind == WEFT_SIG_UNION)
        return classify_struct_type(type, base_offset, classes, force_memory,
                                    errbuf, errlen, depth + 1u);

    rc = weft_abi_layout_type(type, &info, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (type->kind == WEFT_SIG_VOID || type->kind == WEFT_SIG_VAARGS) {
        set_error(errbuf, errlen, "classify: unsupported type '%s' here",
                  weft_sig_kind_name(type->kind));
        return WEFT_ERR_UNSUPPORTED;
    }
    if (type->kind == WEFT_SIG_VA_LIST) {
        *force_memory = 1;
        return WEFT_OK;
    }
    if (info.align > 1 && base_offset % info.align != 0) {
        /* Unaligned fields (e.g. packed struct) force MEMORY. */
        *force_memory = 1;
        return WEFT_OK;
    }

    if (type->kind == WEFT_SIG_LONG_DOUBLE) {
        size_t idx;
        if (base_offset % 8u != 0) {
            *force_memory = 1;
            return WEFT_OK;
        }
        idx = base_offset / 8u;
        if (idx + 1u >= 2u) {
            *force_memory = 1;
            return WEFT_OK;
        }
        classes[idx] = merge_class(classes[idx], WEFT_X64_CLASS_X87);
        classes[idx + 1u] =
            merge_class(classes[idx + 1u], WEFT_X64_CLASS_X87UP);
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_F32 || type->kind == WEFT_SIG_F64) {
        mark_range(classes, base_offset, info.size, WEFT_X64_CLASS_SSE,
                   force_memory);
        return WEFT_OK;
    }
    if (is_integer_kind(type->kind)) {
        mark_range(classes, base_offset, info.size, WEFT_X64_CLASS_INTEGER,
                   force_memory);
        return WEFT_OK;
    }

    set_error(errbuf, errlen, "classify: unsupported type '%s'",
              weft_sig_kind_name(type->kind));
    return WEFT_ERR_UNSUPPORTED;
}

static int finalize_class(const weft_sig_type *type,
                          size_t size, size_t align, int is_aggregate,
                          int force_memory,
                          const weft_x64_class in[2],
                          weft_x64_type_class *out,
                          char *errbuf, size_t errlen)
{
    int n;
    int i;

    (void)errbuf;
    (void)errlen;
    memset(out, 0, sizeof(*out));
    out->size = size;
    out->align = align;
    out->kind = type->kind;
    out->is_aggregate = is_aggregate;
    if (type->kind == WEFT_SIG_VOID || type->kind == WEFT_SIG_VAARGS) {
        out->is_void = 1;
        out->num_eightbytes = 0;
        return WEFT_OK;
    }
    if (size == 0) {
        out->num_eightbytes = 0;
        out->is_memory = 0;
        return WEFT_OK;
    }
    if (size > 16)
        force_memory = 1;
    n = size <= 8 ? 1 : 2;
    out->num_eightbytes = n;
    if (!force_memory) {
        if (in[0] == WEFT_X64_CLASS_X87) {
            if (n < 2 || in[1] != WEFT_X64_CLASS_X87UP)
                force_memory = 1;
        } else if (in[0] == WEFT_X64_CLASS_X87UP) {
            force_memory = 1;
        }
        if (n == 2) {
            if (in[1] == WEFT_X64_CLASS_X87UP &&
                in[0] != WEFT_X64_CLASS_X87)
                force_memory = 1;
            if (in[1] == WEFT_X64_CLASS_X87)
                force_memory = 1;
        }
    }
    if (force_memory) {
        out->is_memory = 1;
        for (i = 0; i < n && i < 2; i++)
            out->cls[i] = WEFT_X64_CLASS_MEMORY;
        return WEFT_OK;
    }
    for (i = 0; i < n && i < 2; i++)
        out->cls[i] = in[i];
    return WEFT_OK;
}

int weft_x64_classify_type(const weft_sig_type *type,
                           weft_x64_type_class *out,
                           char *errbuf, size_t errlen)
{
    weft_abi_type_info info;
    weft_x64_class classes[2] = { WEFT_X64_CLASS_NO_CLASS,
                                  WEFT_X64_CLASS_NO_CLASS };
    int force_memory = 0;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (type == NULL || out == NULL) {
        set_error(errbuf, errlen, "classify: NULL type or output");
        return WEFT_ERR_INVALID;
    }
    if (type->array_count == 0) {
        set_error(errbuf, errlen, "classify: array_count must be positive");
        return WEFT_ERR_INVALID;
    }
    if (type->kind == WEFT_SIG_VAARGS) {
        set_error(errbuf, errlen,
                  "classify: variadic marker 'V' is not a value type");
        return WEFT_ERR_UNSUPPORTED;
    }
    rc = weft_abi_layout_type(type, &info, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (type->kind != WEFT_SIG_VOID) {
        rc = classify_node(type, 0, classes, &force_memory, errbuf, errlen, 0);
        if (rc != WEFT_OK) {
            memset(out, 0, sizeof(*out));
            return rc;
        }
    }
    return finalize_class(type, info.size, info.align, info.is_aggregate,
                          force_memory, classes, out, errbuf, errlen);
}

int weft_x64_classify_layout(const weft_abi_struct_layout *layout,
                             weft_x64_type_class *out,
                             char *errbuf, size_t errlen)
{
    weft_x64_class classes[2] = { WEFT_X64_CLASS_NO_CLASS,
                                  WEFT_X64_CLASS_NO_CLASS };
    int force_memory = 0;
    weft_sig_type stub;
    size_t i;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (layout == NULL || out == NULL) {
        set_error(errbuf, errlen, "classify: NULL layout or output");
        return WEFT_ERR_INVALID;
    }
    if (layout->field_count > 0 && layout->fields == NULL) {
        set_error(errbuf, errlen, "classify: NULL layout fields");
        return WEFT_ERR_INVALID;
    }
    memset(&stub, 0, sizeof(stub));
    stub.kind = layout->is_union ? WEFT_SIG_UNION : WEFT_SIG_STRUCT;
    stub.array_count = 1;

    if (layout->size > 16) {
        force_memory = 1;
    } else if (layout->size > 0) {
        for (i = 0; i < layout->field_count; i++) {
            const weft_abi_field_layout *f = &layout->fields[i];
            if (f->is_bitfield) {
                size_t bit_start, bit_end, b0, b1;
                if (f->bit_width == 0)
                    continue;
                bit_start = f->bit_offset;
                if (bit_start > SIZE_MAX - f->bit_width) {
                    set_error(errbuf, errlen,
                              "classify: bitfield offset overflow");
                    return WEFT_ERR_INVALID;
                }
                bit_end = bit_start + f->bit_width - 1u;
                b0 = bit_start / 8u;
                b1 = bit_end / 8u;
                mark_range(classes, b0, b1 - b0 + 1u,
                           WEFT_X64_CLASS_INTEGER, &force_memory);
            } else {
                if (f->type == NULL) {
                    set_error(errbuf, errlen,
                              "classify: layout field has NULL type");
                    return WEFT_ERR_INVALID;
                }
                rc = classify_node(f->type, f->offset, classes,
                                   &force_memory, errbuf, errlen, 1);
                if (rc != WEFT_OK) {
                    memset(out, 0, sizeof(*out));
                    return rc;
                }
            }
        }
    }
    return finalize_class(&stub, layout->size, layout->align, 1,
                          force_memory, classes, out, errbuf, errlen);
}

int weft_x64_class_passed_in_memory(const weft_x64_type_class *cls)
{
    int i;
    if (cls == NULL)
        return 0;
    if (cls->is_memory)
        return 1;
    for (i = 0; i < cls->num_eightbytes && i < 2; i++) {
        if (cls->cls[i] == WEFT_X64_CLASS_MEMORY ||
            cls->cls[i] == WEFT_X64_CLASS_X87 ||
            cls->cls[i] == WEFT_X64_CLASS_X87UP)
            return 1;
    }
    return 0;
}

const char *weft_x64_class_name(weft_x64_class cls)
{
    switch (cls) {
    case WEFT_X64_CLASS_NO_CLASS: return "NO_CLASS";
    case WEFT_X64_CLASS_INTEGER: return "INTEGER";
    case WEFT_X64_CLASS_SSE: return "SSE";
    case WEFT_X64_CLASS_X87: return "X87";
    case WEFT_X64_CLASS_X87UP: return "X87UP";
    case WEFT_X64_CLASS_MEMORY: return "MEMORY";
    default: return "unknown";
    }
}
