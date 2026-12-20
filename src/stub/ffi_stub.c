/* Host libffi call stub / closure wrapper (task 3.4).
 *
 * Handles host libffi ABI limitations from docs/spikes/abi-nbl.md:
 *  - sub-word integer returns use ffi_arg-sized rvalue storage and truncation;
 *  - arrays inside structs are expanded into repeated ffi struct members;
 *  - unions are mapped to integer ffi types only for 1/2/4/8-byte sizes,
 *    larger unions are rejected with WEFT_ERR_UNSUPPORTED;
 *  - bitfield layouts map to their integer storage unit when size is 1/2/4/8;
 *  - variadic closures require a static complete CIF; dynamic runtime
 *    signatures return WEFT_ERR_UNSUPPORTED via the fallback hook.
 */
#include "stub/weft_stub.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WEFT_STUB_MAX_FFI_ELEMENTS 1024u
#define WEFT_STUB_MAX_DEPTH 32u
#define WEFT_STUB_CIF_CACHE_MAX 64u
#define WEFT_STUB_CIF_CACHE_MAX_KEY 16384u

static _Atomic int64_t g_cif_live = 0;
static _Atomic uint64_t g_cif_hits = 0;
static _Atomic uint64_t g_cif_misses = 0;
static _Atomic uint64_t g_cif_builds = 0;
static _Atomic uint64_t g_cif_published = 0;
static _Atomic uint64_t g_cif_evictions = 0;
static _Atomic uint64_t g_cif_clears = 0;
static _Atomic uint64_t g_cif_bypasses = 0;
static _Atomic uint64_t g_cif_losers = 0;
static _Atomic uint64_t g_cif_after_forks = 0;

static void set_error(char *errbuf, size_t errlen, const char *fmt, ...)
{
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
}

/* ---- owned allocation list ---- */

typedef struct stub_alloc {
    void *ptr;
    struct stub_alloc *next;
} stub_alloc;

static void *stub_alloc_mem(stub_alloc **list, size_t size)
{
    void *p;
    stub_alloc *node;

    if (size == 0)
        size = 1;
    p = calloc(1, size);
    if (p == NULL)
        return NULL;
    node = (stub_alloc *)malloc(sizeof(*node));
    if (node == NULL) {
        free(p);
        return NULL;
    }
    node->ptr = p;
    node->next = *list;
    *list = node;
    return p;
}

static void stub_alloc_free_all(stub_alloc **list)
{
    stub_alloc *cur = *list;
    while (cur != NULL) {
        stub_alloc *next = cur->next;
        free(cur->ptr);
        free(cur);
        cur = next;
    }
    *list = NULL;
}

/* ---- type builder ---- */

struct weft_stub_type {
    ffi_type *ffi;
    stub_alloc *allocs;
    size_t size;
    size_t align;
    weft_sig_kind kind;
    int is_aggregate;
};

typedef struct ffi_elem_list {
    ffi_type **items;
    size_t count;
    size_t cap;
} ffi_elem_list;

static int elem_push(ffi_elem_list *list, ffi_type *t)
{
    if (list->count == list->cap) {
        size_t ncap = list->cap == 0 ? 8 : list->cap * 2;
        ffi_type **ni;
        if (ncap > WEFT_STUB_MAX_FFI_ELEMENTS)
            ncap = WEFT_STUB_MAX_FFI_ELEMENTS;
        if (ncap <= list->cap)
            return -1;
        ni = (ffi_type **)realloc(list->items, ncap * sizeof(*ni));
        if (ni == NULL)
            return -1;
        list->items = ni;
        list->cap = ncap;
    }
    list->items[list->count++] = t;
    return 0;
}

static ffi_type *primitive_ffi_type(weft_sig_kind kind)
{
    switch (kind) {
    case WEFT_SIG_VOID: return &ffi_type_void;
    case WEFT_SIG_U8: return &ffi_type_uint8;
    case WEFT_SIG_I8: return &ffi_type_sint8;
    case WEFT_SIG_U16: return &ffi_type_uint16;
    case WEFT_SIG_I16: return &ffi_type_sint16;
    case WEFT_SIG_U32: return &ffi_type_uint32;
    case WEFT_SIG_I32: return &ffi_type_sint32;
    case WEFT_SIG_U64: return &ffi_type_uint64;
    case WEFT_SIG_I64: return &ffi_type_sint64;
    case WEFT_SIG_PTR: return &ffi_type_pointer;
    case WEFT_SIG_F32: return &ffi_type_float;
    case WEFT_SIG_F64: return &ffi_type_double;
    case WEFT_SIG_LONG_DOUBLE: return &ffi_type_longdouble;
    case WEFT_SIG_VA_LIST: return &ffi_type_pointer;
    default: return NULL;
    }
}

static int build_ffi_type_basic(stub_alloc **allocs, const weft_sig_type *type,
                                unsigned depth, ffi_type **out,
                                char *errbuf, size_t errlen);

static int append_ffi_member(stub_alloc **allocs, const weft_sig_type *type,
                             unsigned depth, ffi_elem_list *elems,
                             char *errbuf, size_t errlen)
{
    ffi_type *ft_core = NULL;
    unsigned count;
    unsigned k;
    int rc;

    if (type->array_count == 0) {
        set_error(errbuf, errlen, "ffi_stub: array_count must be positive");
        return WEFT_ERR_INVALID;
    }
    count = type->array_count;
    if (count > 1) {
        weft_sig_type elem = *type;
        elem.array_count = 1;
        rc = build_ffi_type_basic(allocs, &elem, depth, &ft_core, errbuf,
                                  errlen);
        if (rc != WEFT_OK)
            return rc;
    } else {
        rc = build_ffi_type_basic(allocs, type, depth, &ft_core, errbuf,
                                  errlen);
        if (rc != WEFT_OK)
            return rc;
    }
    if ((size_t)count > WEFT_STUB_MAX_FFI_ELEMENTS - elems->count) {
        set_error(errbuf, errlen,
                  "ffi_stub: array of %u elements exceeds expansion limit %u",
                  count, (unsigned)WEFT_STUB_MAX_FFI_ELEMENTS);
        return WEFT_ERR_UNSUPPORTED;
    }
    for (k = 0; k < count; k++) {
        if (elem_push(elems, ft_core) != 0) {
            set_error(errbuf, errlen,
                      "ffi_stub: too many ffi struct elements (max %u)",
                      (unsigned)WEFT_STUB_MAX_FFI_ELEMENTS);
            return WEFT_ERR_UNSUPPORTED;
        }
    }
    return WEFT_OK;
}

static int stub_type_has_long_double(const weft_sig_type *t, unsigned depth)
{
    size_t i;
    if (t == NULL || depth > 32)
        return 0;
    if (t->kind == WEFT_SIG_LONG_DOUBLE)
        return 1;
    if (t->kind == WEFT_SIG_STRUCT || t->kind == WEFT_SIG_UNION) {
        for (i = 0; i < t->field_count; i++) {
            if (stub_type_has_long_double(&t->fields[i].type, depth + 1))
                return 1;
        }
    }
    return 0;
}

static int build_ffi_type_basic(stub_alloc **allocs, const weft_sig_type *type,
                                unsigned depth, ffi_type **out,
                                char *errbuf, size_t errlen)
{
    ffi_type *prim;

    if (type == NULL || out == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL type or output");
        return WEFT_ERR_INVALID;
    }
    if (type->array_count != 1) {
        set_error(errbuf, errlen,
                  "ffi_stub: array/repetition type is only supported as a "
                  "struct member");
        return WEFT_ERR_UNSUPPORTED;
    }
    if ((type->kind == WEFT_SIG_STRUCT || type->kind == WEFT_SIG_UNION) &&
        stub_type_has_long_double(type, 0)) {
        set_error(errbuf, errlen,
                  "ffi_stub: aggregates containing long double are not "
                  "supported (field-level conversion is not implemented)");
        return WEFT_ERR_UNSUPPORTED;
    }
    if (depth > WEFT_STUB_MAX_DEPTH) {
        set_error(errbuf, errlen,
                  "ffi_stub: type nesting exceeds max depth %u",
                  (unsigned)WEFT_STUB_MAX_DEPTH);
        return WEFT_ERR_UNSUPPORTED;
    }

    if (type->kind == WEFT_SIG_STRUCT) {
        ffi_elem_list elems;
        ffi_type *st;
        ffi_type **arr;
        size_t i;
        int rc;

        if (type->field_count == 0) {
            set_error(errbuf, errlen,
                      "ffi_stub: empty struct is not supported by libffi");
            return WEFT_ERR_UNSUPPORTED;
        }
        if (type->field_count > WEFT_ABI_MAX_FIELDS) {
            set_error(errbuf, errlen, "ffi_stub: too many struct fields");
            return WEFT_ERR_UNSUPPORTED;
        }
        if (type->fields == NULL) {
            set_error(errbuf, errlen, "ffi_stub: NULL struct fields");
            return WEFT_ERR_INVALID;
        }
        memset(&elems, 0, sizeof(elems));
        for (i = 0; i < type->field_count; i++) {
            const weft_sig_type *ft = &type->fields[i].type;
            if (ft->kind == WEFT_SIG_VOID || ft->kind == WEFT_SIG_VAARGS ||
                ft->kind == WEFT_SIG_VA_LIST) {
                set_error(errbuf, errlen,
                          "ffi_stub: invalid struct field type '%s'",
                          weft_sig_kind_name(ft->kind));
                free(elems.items);
                return WEFT_ERR_UNSUPPORTED;
            }
            rc = append_ffi_member(allocs, ft, depth + 1, &elems, errbuf,
                                   errlen);
            if (rc != WEFT_OK) {
                free(elems.items);
                return rc;
            }
        }
        st = (ffi_type *)stub_alloc_mem(allocs, sizeof(*st));
        arr = (ffi_type **)stub_alloc_mem(allocs,
                                          (elems.count + 1) * sizeof(*arr));
        if (st == NULL || arr == NULL) {
            free(elems.items);
            set_error(errbuf, errlen, "ffi_stub: out of memory");
            return WEFT_ERR_NOMEM;
        }
        if (elems.count > 0)
            memcpy(arr, elems.items, elems.count * sizeof(*arr));
        arr[elems.count] = NULL;
        free(elems.items);
        st->size = 0;
        st->alignment = 0;
        st->type = FFI_TYPE_STRUCT;
        st->elements = arr;
        *out = st;
        return WEFT_OK;
    }

    if (type->kind == WEFT_SIG_UNION) {
        weft_abi_type_info info;
        int rc = weft_abi_layout_type(type, &info, errbuf, errlen);
        if (rc != WEFT_OK)
            return rc;
        switch (info.size) {
        case 1: *out = &ffi_type_uint8; return WEFT_OK;
        case 2: *out = &ffi_type_uint16; return WEFT_OK;
        case 4: *out = &ffi_type_uint32; return WEFT_OK;
        case 8: *out = &ffi_type_uint64; return WEFT_OK;
        default:
            set_error(errbuf, errlen,
                      "ffi_stub: union size %zu is unsupported by libffi "
                      "(only 1/2/4/8-byte unions are mapped)",
                      info.size);
            return WEFT_ERR_UNSUPPORTED;
        }
    }

    if (type->kind == WEFT_SIG_VAARGS) {
        set_error(errbuf, errlen,
                  "ffi_stub: variadic marker 'V' is not a value type");
        return WEFT_ERR_UNSUPPORTED;
    }

    prim = primitive_ffi_type(type->kind);
    if (prim == NULL) {
        set_error(errbuf, errlen, "ffi_stub: unsupported type kind %d",
                  (int)type->kind);
        return WEFT_ERR_UNSUPPORTED;
    }
    *out = prim;
    return WEFT_OK;
}

int weft_stub_type_from_sig(const weft_sig_type *type,
                            weft_stub_type **out,
                            char *errbuf, size_t errlen)
{
    weft_stub_type *st;
    weft_abi_type_info info;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (type == NULL || out == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL type or output");
        return WEFT_ERR_INVALID;
    }
    if (type->array_count == 0) {
        set_error(errbuf, errlen, "ffi_stub: array_count must be positive");
        return WEFT_ERR_INVALID;
    }
    if (type->array_count != 1) {
        set_error(errbuf, errlen,
                  "ffi_stub: top-level array/repetition type unsupported");
        return WEFT_ERR_UNSUPPORTED;
    }
    rc = weft_abi_layout_type(type, &info, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    st = (weft_stub_type *)calloc(1, sizeof(*st));
    if (st == NULL) {
        set_error(errbuf, errlen, "ffi_stub: out of memory");
        return WEFT_ERR_NOMEM;
    }
    rc = build_ffi_type_basic(&st->allocs, type, 0, &st->ffi, errbuf,
                              errlen);
    if (rc != WEFT_OK) {
        stub_alloc_free_all(&st->allocs);
        free(st);
        return rc;
    }
    st->size = info.size;
    st->align = info.align;
    st->kind = type->kind;
    st->is_aggregate = info.is_aggregate;
    *out = st;
    return WEFT_OK;
}

int weft_stub_type_from_layout(const weft_abi_struct_layout *layout,
                               weft_stub_type **out,
                               char *errbuf, size_t errlen)
{
    weft_stub_type *st;
    size_t i;
    int has_bitfield = 0;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (layout == NULL || out == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL layout or output");
        return WEFT_ERR_INVALID;
    }
    if (layout->field_count > 0 && layout->fields == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL layout fields");
        return WEFT_ERR_INVALID;
    }
    for (i = 0; i < layout->field_count; i++) {
        if (layout->fields[i].is_bitfield) {
            has_bitfield = 1;
            break;
        }
    }
    if (!has_bitfield) {
        set_error(errbuf, errlen,
                  "ffi_stub: layout without bitfields should be described by "
                  "a signature type");
        return WEFT_ERR_UNSUPPORTED;
    }
    st = (weft_stub_type *)calloc(1, sizeof(*st));
    if (st == NULL) {
        set_error(errbuf, errlen, "ffi_stub: out of memory");
        return WEFT_ERR_NOMEM;
    }
    switch (layout->size) {
    case 1: st->ffi = &ffi_type_uint8; break;
    case 2: st->ffi = &ffi_type_uint16; break;
    case 4: st->ffi = &ffi_type_uint32; break;
    case 8: st->ffi = &ffi_type_uint64; break;
    default:
        set_error(errbuf, errlen,
                  "ffi_stub: bitfield aggregate size %zu unsupported "
                  "(only 1/2/4/8-byte storage units are mapped)",
                  layout->size);
        free(st);
        return WEFT_ERR_UNSUPPORTED;
    }
    st->size = layout->size;
    st->align = layout->align;
    st->kind = layout->is_union ? WEFT_SIG_UNION : WEFT_SIG_STRUCT;
    st->is_aggregate = 1;
    *out = st;
    return WEFT_OK;
}

ffi_type *weft_stub_type_ffi(const weft_stub_type *type)
{
    return type != NULL ? type->ffi : NULL;
}

size_t weft_stub_type_size(const weft_stub_type *type)
{
    return type != NULL ? type->size : 0;
}

void weft_stub_type_destroy(weft_stub_type *type)
{
    if (type == NULL)
        return;
    stub_alloc_free_all(&type->allocs);
    free(type);
}

/* ---- value/ffi conversions ---- */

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

static uint64_t read_le_n(const unsigned char *p, size_t n)
{
    uint64_t v = 0;
    size_t i;
    if (n > 8)
        n = 8;
    for (i = 0; i < n; i++)
        v |= ((uint64_t)p[i]) << (8u * i);
    return v;
}

static void write_le_n(unsigned char *p, uint64_t v, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        p[i] = (unsigned char)((v >> (8u * i)) & 0xFFu);
}

static uint64_t normalize_int_value(weft_sig_kind kind, size_t bytes,
                                    uint64_t raw)
{
    unsigned bits;
    uint64_t mask, v;

    if (bytes > 8)
        bytes = 8;
    bits = (unsigned)(bytes * 8u);
    mask = bits >= 64 ? UINT64_MAX : (((uint64_t)1 << bits) - 1u);
    v = raw & mask;
    if (is_signed_kind(kind) && bits < 64) {
        if (v & ((uint64_t)1 << (bits - 1u)))
            v |= ~mask;
    }
    return v;
}

/* ---- CIF ---- */

struct weft_stub_cif {
    ffi_cif cif;
    ffi_type **arg_ffi;
    ffi_type *ret_ffi;
    weft_sig_type *arg_types;
    weft_sig_type ret_type;
    size_t nargs;
    size_t nfixed;
    int is_variadic;
    stub_alloc *allocs;
    _Atomic uint32_t refs;
};

static void type_deep_free(weft_sig_type *t)
{
    size_t i;

    if (t == NULL)
        return;
    if (t->fields != NULL) {
        for (i = 0; i < t->field_count; i++)
            type_deep_free(&t->fields[i].type);
        free(t->fields);
    }
    t->fields = NULL;
    t->field_count = 0;
}

static int type_deep_copy(const weft_sig_type *src, weft_sig_type *dst,
                          unsigned depth, char *errbuf, size_t errlen)
{
    size_t i;
    int rc;

    if (src == NULL || dst == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL type copy operand");
        return WEFT_ERR_INVALID;
    }
    if (depth > WEFT_STUB_MAX_DEPTH) {
        set_error(errbuf, errlen,
                  "ffi_stub: type nesting exceeds max depth %u",
                  (unsigned)WEFT_STUB_MAX_DEPTH);
        return WEFT_ERR_UNSUPPORTED;
    }
    memset(dst, 0, sizeof(*dst));
    dst->kind = src->kind;
    dst->array_count = src->array_count;
    if (src->kind == WEFT_SIG_STRUCT || src->kind == WEFT_SIG_UNION) {
        if (src->field_count > WEFT_SIG_MAX_FIELDS) {
            set_error(errbuf, errlen, "ffi_stub: too many struct fields");
            return WEFT_ERR_UNSUPPORTED;
        }
        if (src->field_count > 0 && src->fields == NULL) {
            set_error(errbuf, errlen, "ffi_stub: NULL struct fields");
            return WEFT_ERR_INVALID;
        }
        if (src->field_count == 0)
            return WEFT_OK;
        dst->fields = (weft_sig_field *)calloc(src->field_count,
                                               sizeof(*dst->fields));
        if (dst->fields == NULL) {
            set_error(errbuf, errlen, "ffi_stub: out of memory");
            return WEFT_ERR_NOMEM;
        }
        dst->field_count = src->field_count;
        for (i = 0; i < src->field_count; i++) {
            rc = type_deep_copy(&src->fields[i].type, &dst->fields[i].type,
                                depth + 1, errbuf, errlen);
            if (rc != WEFT_OK) {
                type_deep_free(dst);
                return rc;
            }
        }
    }
    return WEFT_OK;
}

static void cif_release(weft_stub_cif *cif)
{
    uint32_t prev;
    size_t i;

    if (cif == NULL)
        return;
    prev = atomic_fetch_sub_explicit(&cif->refs, 1u, memory_order_acq_rel);
    if (prev != 1u)
        return;
    (void)atomic_fetch_sub_explicit(&g_cif_live, 1, memory_order_relaxed);
    type_deep_free(&cif->ret_type);
    if (cif->arg_types != NULL) {
        for (i = 0; i < cif->nargs; i++)
            type_deep_free(&cif->arg_types[i]);
        free(cif->arg_types);
    }
    stub_alloc_free_all(&cif->allocs);
    free(cif);
}

static void cif_retain(weft_stub_cif *cif)
{
    if (cif != NULL)
        (void)atomic_fetch_add_explicit(&cif->refs, 1u, memory_order_relaxed);
}

static int validate_ffi_type_size(const weft_sig_type *type, ffi_type *ft,
                                  char *errbuf, size_t errlen)
{
    weft_abi_type_info info;
    int rc;

    if (type->kind != WEFT_SIG_STRUCT && type->kind != WEFT_SIG_UNION)
        return WEFT_OK;
    rc = weft_abi_layout_type(type, &info, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (ft->size != info.size) {
        set_error(errbuf, errlen,
                  "ffi_stub: libffi computed size %zu differs from layout "
                  "size %zu",
                  ft->size, info.size);
        return WEFT_ERR_UNSUPPORTED;
    }
    return WEFT_OK;
}

static int cif_validate_args(const weft_sig_type *ret_type,
                             const weft_sig_type *arg_types,
                             size_t nargs, size_t nfixed,
                             weft_stub_cif **out,
                             char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (ret_type == NULL || out == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL return type or output");
        return WEFT_ERR_INVALID;
    }
    if (nargs > 0 && arg_types == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL argument types");
        return WEFT_ERR_INVALID;
    }
    if (nfixed > nargs) {
        set_error(errbuf, errlen, "ffi_stub: nfixed %zu > nargs %zu", nfixed,
                  nargs);
        return WEFT_ERR_INVALID;
    }
    if (nargs > nfixed && nfixed == 0) {
        set_error(errbuf, errlen,
                  "ffi_stub: variadic CIF requires at least one fixed arg");
        return WEFT_ERR_INVALID;
    }
    if (nargs > WEFT_SIG_MAX_ARGS) {
        set_error(errbuf, errlen, "ffi_stub: too many arguments");
        return WEFT_ERR_UNSUPPORTED;
    }
    return WEFT_OK;
}

int weft_stub_cif_from_types(const weft_sig_type *ret_type,
                             const weft_sig_type *arg_types,
                             size_t nargs, size_t nfixed,
                             weft_stub_cif **out,
                             char *errbuf, size_t errlen)
{
    weft_stub_cif *cif;
    ffi_status fst;
    size_t i;
    int rc;

    rc = cif_validate_args(ret_type, arg_types, nargs, nfixed, out, errbuf,
                           errlen);
    if (rc != WEFT_OK)
        return rc;

    cif = (weft_stub_cif *)calloc(1, sizeof(*cif));
    if (cif == NULL) {
        set_error(errbuf, errlen, "ffi_stub: out of memory");
        return WEFT_ERR_NOMEM;
    }
    (void)atomic_fetch_add_explicit(&g_cif_live, 1, memory_order_relaxed);
    cif->nargs = nargs;
    cif->nfixed = nfixed;
    cif->is_variadic = nargs > nfixed;
    atomic_init(&cif->refs, 1u);
    rc = type_deep_copy(ret_type, &cif->ret_type, 0, errbuf, errlen);
    if (rc != WEFT_OK)
        goto fail;
    if (nargs > 0) {
        cif->arg_types = (weft_sig_type *)calloc(nargs,
                                                 sizeof(*cif->arg_types));
        if (cif->arg_types == NULL) {
            set_error(errbuf, errlen, "ffi_stub: out of memory");
            rc = WEFT_ERR_NOMEM;
            goto fail;
        }
        for (i = 0; i < nargs; i++) {
            rc = type_deep_copy(&arg_types[i], &cif->arg_types[i], 0, errbuf,
                                errlen);
            if (rc != WEFT_OK)
                goto fail;
        }
        cif->arg_ffi = (ffi_type **)stub_alloc_mem(&cif->allocs,
                                                   nargs * sizeof(ffi_type *));
        if (cif->arg_ffi == NULL) {
            set_error(errbuf, errlen, "ffi_stub: out of memory");
            rc = WEFT_ERR_NOMEM;
            goto fail;
        }
    }

    if (cif->ret_type.kind == WEFT_SIG_VOID) {
        cif->ret_ffi = &ffi_type_void;
    } else {
        rc = build_ffi_type_basic(&cif->allocs, &cif->ret_type, 0,
                                  &cif->ret_ffi, errbuf, errlen);
        if (rc != WEFT_OK)
            goto fail;
    }
    for (i = 0; i < nargs; i++) {
        if (cif->arg_types[i].kind == WEFT_SIG_VOID ||
            cif->arg_types[i].kind == WEFT_SIG_VAARGS) {
            set_error(errbuf, errlen,
                      "ffi_stub: invalid argument %zu type '%s'", i,
                      weft_sig_kind_name(cif->arg_types[i].kind));
            rc = WEFT_ERR_UNSUPPORTED;
            goto fail;
        }
        rc = build_ffi_type_basic(&cif->allocs, &cif->arg_types[i], 0,
                                  &cif->arg_ffi[i], errbuf, errlen);
        if (rc != WEFT_OK)
            goto fail;
    }

    if (cif->is_variadic) {
        fst = ffi_prep_cif_var(&cif->cif, FFI_DEFAULT_ABI,
                               (unsigned)nfixed, (unsigned)nargs,
                               cif->ret_ffi, cif->arg_ffi);
    } else {
        fst = ffi_prep_cif(&cif->cif, FFI_DEFAULT_ABI, (unsigned)nargs,
                           cif->ret_ffi, cif->arg_ffi);
    }
    if (fst != FFI_OK) {
        set_error(errbuf, errlen,
                  "ffi_stub: ffi_prep_cif%s failed with status %d",
                  cif->is_variadic ? "_var" : "", (int)fst);
        rc = WEFT_ERR_UNSUPPORTED;
        goto fail;
    }

    rc = validate_ffi_type_size(&cif->ret_type, cif->ret_ffi, errbuf, errlen);
    if (rc != WEFT_OK)
        goto fail;
    for (i = 0; i < nargs; i++) {
        rc = validate_ffi_type_size(&cif->arg_types[i], cif->arg_ffi[i],
                                    errbuf, errlen);
        if (rc != WEFT_OK)
            goto fail;
    }

    *out = cif;
    return WEFT_OK;

fail:
    atomic_store_explicit(&cif->refs, 1u, memory_order_relaxed);
    cif_release(cif);
    return rc;
}

int weft_stub_cif_from_sig(const weft_sig_parsed *sig,
                           weft_stub_cif **out,
                           char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (sig == NULL || out == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL signature or output");
        return WEFT_ERR_INVALID;
    }
    if (sig->is_variadic) {
        set_error(errbuf, errlen,
                  "ffi_stub: signature contains variadic 'V'; use "
                  "weft_stub_cif_from_types with the complete promoted "
                  "argument type list");
        return WEFT_ERR_UNSUPPORTED;
    }
    return weft_stub_cif_from_types(&sig->ret, sig->args, sig->arg_count,
                                    sig->arg_count, out, errbuf, errlen);
}

/* ---- bounded, thread-safe, self-contained CIF cache ---- */

typedef struct cif_cache_entry {
    unsigned char *key;
    size_t key_len;
    weft_stub_cif *cif;
    struct cif_cache_entry *next;
} cif_cache_entry;

typedef struct cif_key_buf {
    unsigned char *p;
    size_t len;
    size_t cap;
    int fail;
} cif_key_buf;

static pthread_mutex_t g_cif_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static cif_cache_entry *g_cif_cache_head = NULL;
static size_t g_cif_cache_count = 0;
static uint64_t g_cif_cache_generation = 1;

static void key_reserve(cif_key_buf *k, size_t add)
{
    size_t need;
    size_t ncap;
    unsigned char *np;

    if (k->fail)
        return;
    if (add > WEFT_STUB_CIF_CACHE_MAX_KEY - k->len) {
        k->fail = 1;
        return;
    }
    need = k->len + add;
    if (need <= k->cap)
        return;
    ncap = k->cap == 0 ? 128u : k->cap;
    while (ncap < need) {
        if (ncap > WEFT_STUB_CIF_CACHE_MAX_KEY / 2u) {
            ncap = WEFT_STUB_CIF_CACHE_MAX_KEY;
            break;
        }
        ncap *= 2u;
    }
    if (ncap > WEFT_STUB_CIF_CACHE_MAX_KEY)
        ncap = WEFT_STUB_CIF_CACHE_MAX_KEY;
    if (ncap < need) {
        k->fail = 1;
        return;
    }
    np = (unsigned char *)realloc(k->p, ncap);
    if (np == NULL) {
        k->fail = 1;
        return;
    }
    k->p = np;
    k->cap = ncap;
}

static void key_put_bytes(cif_key_buf *k, const void *p, size_t n)
{
    key_reserve(k, n);
    if (k->fail)
        return;
    memcpy(k->p + k->len, p, n);
    k->len += n;
}

static void key_put_u32(cif_key_buf *k, uint32_t v)
{
    unsigned char b[4];
    int i;
    for (i = 0; i < 4; i++)
        b[i] = (unsigned char)((v >> (8 * i)) & 0xFFu);
    key_put_bytes(k, b, sizeof(b));
}

static void key_put_u64(cif_key_buf *k, uint64_t v)
{
    unsigned char b[8];
    int i;
    for (i = 0; i < 8; i++)
        b[i] = (unsigned char)((v >> (8 * i)) & 0xFFu);
    key_put_bytes(k, b, sizeof(b));
}

static void key_put_type(cif_key_buf *k, const weft_sig_type *t,
                         unsigned depth)
{
    size_t i;

    if (k->fail)
        return;
    if (t == NULL || depth > WEFT_STUB_MAX_DEPTH ||
        t->field_count > WEFT_SIG_MAX_FIELDS) {
        k->fail = 1;
        return;
    }
    key_put_u32(k, (uint32_t)t->kind);
    key_put_u32(k, t->array_count);
    key_put_u64(k, (uint64_t)t->field_count);
    if (t->kind == WEFT_SIG_STRUCT || t->kind == WEFT_SIG_UNION) {
        if (t->field_count > 0 && t->fields == NULL) {
            k->fail = 1;
            return;
        }
        for (i = 0; i < t->field_count; i++)
            key_put_type(k, &t->fields[i].type, depth + 1);
    }
}

static weft_stub_cif *cif_cache_lookup_locked(const unsigned char *key,
                                              size_t key_len)
{
    cif_cache_entry **link = &g_cif_cache_head;

    while (*link != NULL) {
        cif_cache_entry *e = *link;
        if (e->key_len == key_len &&
            memcmp(e->key, key, key_len) == 0) {
            *link = e->next;
            e->next = g_cif_cache_head;
            g_cif_cache_head = e;
            cif_retain(e->cif);
            return e->cif;
        }
        link = &e->next;
    }
    return NULL;
}

static void cif_cache_evict_tail_locked(void)
{
    cif_cache_entry **link = &g_cif_cache_head;
    cif_cache_entry *victim;

    if (g_cif_cache_count < WEFT_STUB_CIF_CACHE_MAX)
        return;
    while ((*link) != NULL && (*link)->next != NULL)
        link = &(*link)->next;
    victim = *link;
    if (victim == NULL)
        return;
    *link = NULL;
    g_cif_cache_count--;
    (void)atomic_fetch_add_explicit(&g_cif_evictions, 1u,
                                    memory_order_relaxed);
    cif_release(victim->cif);
    free(victim->key);
    free(victim);
}

static int cif_from_types_cached_impl(const weft_sig_type *ret_type,
                                      const weft_sig_type *arg_types,
                                      size_t nargs, size_t nfixed,
                                      weft_stub_cif **out,
                                      char *errbuf, size_t errlen)
{
    cif_key_buf kb;
    weft_stub_cif *cif = NULL;
    cif_cache_entry *node = NULL;
    unsigned char *k_copy = NULL;
    uint64_t gen = 0;
    uint64_t base_gen;
    int use_key;
    size_t i;
    int rc;

    memset(&kb, 0, sizeof(kb));
    rc = cif_validate_args(ret_type, arg_types, nargs, nfixed, out, errbuf,
                           errlen);
    if (rc != WEFT_OK)
        return rc;
    key_put_u64(&kb, (uint64_t)nargs);
    key_put_u64(&kb, (uint64_t)nfixed);
    key_put_type(&kb, ret_type, 0);
    for (i = 0; i < nargs; i++)
        key_put_type(&kb, &arg_types[i], 0);
    use_key = !kb.fail && kb.len > 0;
    if (use_key) {
        weft_stub_cif *hit;
        pthread_mutex_lock(&g_cif_cache_lock);
        hit = cif_cache_lookup_locked(kb.p, kb.len);
        base_gen = g_cif_cache_generation;
        pthread_mutex_unlock(&g_cif_cache_lock);
        if (hit != NULL) {
            (void)atomic_fetch_add_explicit(&g_cif_hits, 1u,
                                            memory_order_relaxed);
            free(kb.p);
            *out = hit;
            return WEFT_OK;
        }
        (void)atomic_fetch_add_explicit(&g_cif_misses, 1u,
                                        memory_order_relaxed);
    } else {
        (void)atomic_fetch_add_explicit(&g_cif_bypasses, 1u,
                                        memory_order_relaxed);
        base_gen = 0;
    }

    rc = weft_stub_cif_from_types(ret_type, arg_types, nargs, nfixed, &cif,
                                  errbuf, errlen);
    if (rc != WEFT_OK) {
        free(kb.p);
        return rc;
    }
    if (use_key)
        (void)atomic_fetch_add_explicit(&g_cif_builds, 1u,
                                        memory_order_relaxed);
    if (!use_key) {
        free(kb.p);
        *out = cif;
        return WEFT_OK;
    }

    node = (cif_cache_entry *)calloc(1, sizeof(*node));
    k_copy = (unsigned char *)malloc(kb.len);
    if (node == NULL || k_copy == NULL) {
        (void)atomic_fetch_add_explicit(&g_cif_bypasses, 1u,
                                        memory_order_relaxed);
        free(node);
        free(k_copy);
        free(kb.p);
        *out = cif;
        return WEFT_OK;
    }
    memcpy(k_copy, kb.p, kb.len);
    free(kb.p);

    pthread_mutex_lock(&g_cif_cache_lock);
    gen = g_cif_cache_generation;
    if (gen == base_gen) {
        weft_stub_cif *hit = cif_cache_lookup_locked(k_copy, kb.len);
        if (hit != NULL) {
            (void)atomic_fetch_add_explicit(&g_cif_losers, 1u,
                                            memory_order_relaxed);
            pthread_mutex_unlock(&g_cif_cache_lock);
            cif_release(cif);
            free(k_copy);
            free(node);
            *out = hit;
            return WEFT_OK;
        }
        cif_cache_evict_tail_locked();
        node->key = k_copy;
        node->key_len = kb.len;
        node->cif = cif;
        cif_retain(cif);
        node->next = g_cif_cache_head;
        g_cif_cache_head = node;
        g_cif_cache_count++;
        (void)atomic_fetch_add_explicit(&g_cif_published, 1u,
                                        memory_order_relaxed);
        pthread_mutex_unlock(&g_cif_cache_lock);
        *out = cif;
        return WEFT_OK;
    }
    pthread_mutex_unlock(&g_cif_cache_lock);
    free(k_copy);
    free(node);
    *out = cif;
    return WEFT_OK;
}

int weft_stub_cif_from_sig_cached(const weft_sig_parsed *sig,
                                  weft_stub_cif **out,
                                  char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (sig == NULL || out == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL signature or output");
        return WEFT_ERR_INVALID;
    }
    if (sig->is_variadic) {
        set_error(errbuf, errlen,
                  "ffi_stub: signature contains variadic 'V'; use "
                  "weft_stub_cif_from_types_cached with the complete promoted "
                  "argument type list");
        return WEFT_ERR_UNSUPPORTED;
    }
    return cif_from_types_cached_impl(&sig->ret, sig->args, sig->arg_count,
                                      sig->arg_count, out, errbuf, errlen);
}

int weft_stub_cif_from_types_cached(const weft_sig_type *ret_type,
                                    const weft_sig_type *arg_types,
                                    size_t nargs, size_t nfixed,
                                    weft_stub_cif **out,
                                    char *errbuf, size_t errlen)
{
    return cif_from_types_cached_impl(ret_type, arg_types, nargs, nfixed, out,
                                      errbuf, errlen);
}

void weft_stub_cif_cache_clear(void)
{
    cif_cache_entry *cur;

    pthread_mutex_lock(&g_cif_cache_lock);
    g_cif_cache_generation++;
    (void)atomic_fetch_add_explicit(&g_cif_clears, 1u, memory_order_relaxed);
    cur = g_cif_cache_head;
    g_cif_cache_head = NULL;
    g_cif_cache_count = 0;
    pthread_mutex_unlock(&g_cif_cache_lock);
    while (cur != NULL) {
        cif_cache_entry *next = cur->next;
        cif_release(cur->cif);
        free(cur->key);
        free(cur);
        cur = next;
    }
}

void weft_stub_cif_cache_after_fork(void)
{
    cif_cache_entry *cur;

    /* The child inherits only the forking thread, so any lock state or cache
     * entries retained across fork are reset/dropped. Any caller pins held by
     * vanished threads remain valid refcounts in the child's private copy. */
    pthread_mutex_init(&g_cif_cache_lock, NULL);
    g_cif_cache_generation++;
    cur = g_cif_cache_head;
    g_cif_cache_head = NULL;
    g_cif_cache_count = 0;
    while (cur != NULL) {
        cif_cache_entry *next = cur->next;
        cif_release(cur->cif);
        free(cur->key);
        free(cur);
        cur = next;
    }
    (void)atomic_fetch_add_explicit(&g_cif_after_forks, 1u,
                                    memory_order_relaxed);
}

void weft_stub_cif_cache_stats_get(weft_stub_cif_cache_stats *out)
{
    size_t entries;

    if (out == NULL)
        return;
    pthread_mutex_lock(&g_cif_cache_lock);
    entries = g_cif_cache_count;
    pthread_mutex_unlock(&g_cif_cache_lock);
    memset(out, 0, sizeof(*out));
    out->entries = entries;
    out->max_entries = WEFT_STUB_CIF_CACHE_MAX;
    out->max_key_bytes = WEFT_STUB_CIF_CACHE_MAX_KEY;
    out->hits = atomic_load_explicit(&g_cif_hits, memory_order_relaxed);
    out->misses = atomic_load_explicit(&g_cif_misses, memory_order_relaxed);
    out->builds = atomic_load_explicit(&g_cif_builds, memory_order_relaxed);
    out->published =
        atomic_load_explicit(&g_cif_published, memory_order_relaxed);
    out->evictions =
        atomic_load_explicit(&g_cif_evictions, memory_order_relaxed);
    out->clears = atomic_load_explicit(&g_cif_clears, memory_order_relaxed);
    out->bypasses =
        atomic_load_explicit(&g_cif_bypasses, memory_order_relaxed);
    out->losers = atomic_load_explicit(&g_cif_losers, memory_order_relaxed);
    out->after_forks =
        atomic_load_explicit(&g_cif_after_forks, memory_order_relaxed);
    out->live_cifs =
        atomic_load_explicit(&g_cif_live, memory_order_relaxed);
}

void weft_stub_cif_cache_stats_reset(void)
{
    atomic_store_explicit(&g_cif_hits, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cif_misses, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cif_builds, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cif_published, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cif_evictions, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cif_clears, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cif_bypasses, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cif_losers, 0, memory_order_relaxed);
    atomic_store_explicit(&g_cif_after_forks, 0, memory_order_relaxed);
}

void weft_stub_cif_destroy(weft_stub_cif *cif)
{
    cif_release(cif);
}

static int prepare_scalar_arg(const weft_sig_type *type,
                              const weft_abi_value *val,
                              void *storage16, size_t *out_ffi_size,
                              char *errbuf, size_t errlen)
{
    weft_abi_type_info info;
    int rc = weft_abi_layout_type(type, &info, errbuf, errlen);

    if (rc != WEFT_OK)
        return rc;
    *out_ffi_size = info.size;
    if (is_integer_kind(type->kind)) {
        if (val->kind != WEFT_ABI_VALUE_INT) {
            set_error(errbuf, errlen,
                      "ffi_stub: integer/pointer argument expects INT value");
            return WEFT_ERR_INVALID;
        }
        write_le_n((unsigned char *)storage16, val->u64, info.size);
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_VA_LIST) {
        if (val->kind != WEFT_ABI_VALUE_INT) {
            set_error(errbuf, errlen,
                      "ffi_stub: va_list argument expects INT pointer value");
            return WEFT_ERR_INVALID;
        }
        write_le_n((unsigned char *)storage16, val->u64, 8);
        *out_ffi_size = 8;
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_F32) {
        if (val->kind != WEFT_ABI_VALUE_F32) {
            set_error(errbuf, errlen, "ffi_stub: float argument expects F32");
            return WEFT_ERR_INVALID;
        }
        write_le_n((unsigned char *)storage16, val->u64 & 0xFFFFFFFFULL, 4);
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_F64) {
        if (val->kind != WEFT_ABI_VALUE_F64) {
            set_error(errbuf, errlen, "ffi_stub: double argument expects F64");
            return WEFT_ERR_INVALID;
        }
        write_le_n((unsigned char *)storage16, val->u64, 8);
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_LONG_DOUBLE) {
        if (val->kind != WEFT_ABI_VALUE_LONG_DOUBLE) {
            set_error(errbuf, errlen,
                      "ffi_stub: long double argument expects LONG_DOUBLE");
            return WEFT_ERR_INVALID;
        }
        rc = weft_long_double_x87_to_binary128(val->bytes,
                                               (unsigned char *)storage16,
                                               errbuf, errlen);
        return rc;
    }
    set_error(errbuf, errlen, "ffi_stub: unsupported scalar arg '%s'",
              weft_sig_kind_name(type->kind));
    return WEFT_ERR_UNSUPPORTED;
}

int weft_stub_cif_call(weft_stub_cif *cif, void *fn,
                       const weft_abi_value *args,
                       weft_abi_value *ret_out,
                       char *errbuf, size_t errlen)
{
    void **argv = NULL;
    void **owned = NULL;
    size_t owned_count = 0;
    unsigned char *rv = NULL;
    size_t rv_alloc = 0;
    void *agg_buf = NULL;
    size_t agg_buf_size = 0;
    weft_abi_type_info ret_info;
    size_t i;
    int rc = WEFT_OK;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (ret_out != NULL) {
        agg_buf = (void *)ret_out->ptr;
        agg_buf_size = ret_out->size;
        memset(ret_out, 0, sizeof(*ret_out));
    }
    if (cif == NULL || fn == NULL || ret_out == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL cif, fn or ret_out");
        return WEFT_ERR_INVALID;
    }
    if (cif->nargs > 0 && args == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL args array");
        return WEFT_ERR_INVALID;
    }
    memset(&ret_info, 0, sizeof(ret_info));
    rc = weft_abi_layout_type(&cif->ret_type, &ret_info, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    /* Validate destination buffer for >16B aggregate return before calling. */
    if ((cif->ret_type.kind == WEFT_SIG_STRUCT ||
         cif->ret_type.kind == WEFT_SIG_UNION) &&
        ret_info.size > 16) {
        if (agg_buf == NULL || agg_buf_size < ret_info.size) {
            set_error(errbuf, errlen,
                      "ffi_stub: aggregate return of %zu bytes requires "
                      "ret_out->ptr/ret_out->size buffer >= %zu",
                      ret_info.size, ret_info.size);
            return WEFT_ERR_INVALID;
        }
    }

    if (cif->nargs > 0) {
        argv = (void **)calloc(cif->nargs, sizeof(*argv));
        owned = (void **)calloc(cif->nargs, sizeof(*owned));
        if (argv == NULL || owned == NULL) {
            set_error(errbuf, errlen, "ffi_stub: out of memory");
            rc = WEFT_ERR_NOMEM;
            goto done;
        }
    }
    for (i = 0; i < cif->nargs; i++) {
        const weft_sig_type *type = &cif->arg_types[i];
        const weft_abi_value *val = &args[i];
        weft_abi_type_info info;

        rc = weft_abi_layout_type(type, &info, errbuf, errlen);
        if (rc != WEFT_OK)
            goto done;
        if (type->kind == WEFT_SIG_STRUCT || type->kind == WEFT_SIG_UNION) {
            if (val->kind != WEFT_ABI_VALUE_MEMORY) {
                set_error(errbuf, errlen,
                          "ffi_stub: aggregate arg %zu expects MEMORY value",
                          i);
                rc = WEFT_ERR_INVALID;
                goto done;
            }
            if ((val->ptr == NULL && info.size > 0) ||
                val->size < info.size) {
                set_error(errbuf, errlen,
                          "ffi_stub: aggregate arg %zu buffer too small "
                          "(%zu < %zu)",
                          i, val->size, info.size);
                rc = WEFT_ERR_INVALID;
                goto done;
            }
            argv[i] = (void *)val->ptr;
        } else {
            unsigned char *storage =
                (unsigned char *)calloc(1, 16);
            size_t ffi_size = 0;
            if (storage == NULL) {
                set_error(errbuf, errlen, "ffi_stub: out of memory");
                rc = WEFT_ERR_NOMEM;
                goto done;
            }
            owned[owned_count++] = storage;
            rc = prepare_scalar_arg(type, val, storage, &ffi_size, errbuf,
                                    errlen);
            if (rc != WEFT_OK)
                goto done;
            argv[i] = storage;
        }
    }

    if (cif->ret_type.kind != WEFT_SIG_VOID) {
        size_t need = cif->ret_ffi->size;
        if (need < sizeof(ffi_arg))
            need = sizeof(ffi_arg);
        if (need < sizeof(long double))
            need = sizeof(long double);
        rv_alloc = need;
        rv = (unsigned char *)calloc(1, rv_alloc);
        if (rv == NULL) {
            set_error(errbuf, errlen, "ffi_stub: out of memory");
            rc = WEFT_ERR_NOMEM;
            goto done;
        }
    }

    ffi_call(&cif->cif, FFI_FN(fn), rv, argv);

    if (cif->ret_type.kind == WEFT_SIG_VOID) {
        ret_out->kind = WEFT_ABI_VALUE_VOID;
        rc = WEFT_OK;
        goto done;
    }
    if (is_integer_kind(cif->ret_type.kind)) {
        ret_out->kind = WEFT_ABI_VALUE_INT;
        ret_out->u64 = normalize_int_value(cif->ret_type.kind, ret_info.size,
                                           read_le_n(rv, 8));
        rc = WEFT_OK;
        goto done;
    }
    if (cif->ret_type.kind == WEFT_SIG_VA_LIST) {
        ret_out->kind = WEFT_ABI_VALUE_INT;
        ret_out->u64 = read_le_n(rv, 8);
        rc = WEFT_OK;
        goto done;
    }
    if (cif->ret_type.kind == WEFT_SIG_F32) {
        ret_out->kind = WEFT_ABI_VALUE_F32;
        ret_out->u64 = read_le_n(rv, 4);
        rc = WEFT_OK;
        goto done;
    }
    if (cif->ret_type.kind == WEFT_SIG_F64) {
        ret_out->kind = WEFT_ABI_VALUE_F64;
        ret_out->u64 = read_le_n(rv, 8);
        rc = WEFT_OK;
        goto done;
    }
    if (cif->ret_type.kind == WEFT_SIG_LONG_DOUBLE) {
        ret_out->kind = WEFT_ABI_VALUE_LONG_DOUBLE;
        rc = weft_long_double_binary128_to_x87(rv, ret_out->bytes, errbuf,
                                               errlen);
        goto done;
    }
    if (cif->ret_type.kind == WEFT_SIG_STRUCT ||
        cif->ret_type.kind == WEFT_SIG_UNION) {
        ret_out->kind = WEFT_ABI_VALUE_MEMORY;
        ret_out->size = ret_info.size;
        if (ret_info.size <= 16) {
            size_t n = ret_info.size < 16 ? ret_info.size : 16;
            if (n > 0)
                memcpy(ret_out->bytes, rv, n);
            ret_out->ptr = NULL;
        } else {
            memcpy(agg_buf, rv, ret_info.size);
            ret_out->ptr = agg_buf;
        }
        rc = WEFT_OK;
        goto done;
    }
    set_error(errbuf, errlen, "ffi_stub: unsupported return type '%s'",
              weft_sig_kind_name(cif->ret_type.kind));
    rc = WEFT_ERR_UNSUPPORTED;

done:
    for (i = 0; i < owned_count; i++)
        free(owned[i]);
    free(owned);
    free(argv);
    free(rv);
    return rc;
}

int weft_stub_call(void *fn, const weft_sig_parsed *sig,
                   const weft_abi_value *args,
                   weft_abi_value *ret_out,
                   char *errbuf, size_t errlen)
{
    weft_stub_cif *cif = NULL;
    int rc;

    rc = weft_stub_cif_from_sig_cached(sig, &cif, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    rc = weft_stub_cif_call(cif, fn, args, ret_out, errbuf, errlen);
    weft_stub_cif_destroy(cif);
    return rc;
}

int weft_stub_call_var(void *fn,
                       const weft_sig_type *ret_type,
                       const weft_sig_type *arg_types,
                       size_t nargs, size_t nfixed,
                       const weft_abi_value *args,
                       weft_abi_value *ret_out,
                       char *errbuf, size_t errlen)
{
    weft_stub_cif *cif = NULL;
    int rc;

    rc = weft_stub_cif_from_types_cached(ret_type, arg_types, nargs, nfixed,
                                         &cif, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    rc = weft_stub_cif_call(cif, fn, args, ret_out, errbuf, errlen);
    weft_stub_cif_destroy(cif);
    return rc;
}

/* ---- closure ---- */

struct weft_stub_closure {
    weft_stub_cif *cif;
    weft_stub_callback_fn callback;
    void *userdata;
    ffi_closure *ffi_closure;
    void *code;
};

static int value_from_ffi_arg(const weft_sig_type *type,
                              void *storage,
                              weft_abi_value *out,
                              char *errbuf, size_t errlen)
{
    weft_abi_type_info info;
    const unsigned char *src = (const unsigned char *)storage;
    int rc;

    memset(out, 0, sizeof(*out));
    if (storage == NULL) {
        set_error(errbuf, errlen, "ffi_stub: closure arg storage NULL");
        return WEFT_ERR_INVALID;
    }
    rc = weft_abi_layout_type(type, &info, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (is_integer_kind(type->kind)) {
        out->kind = WEFT_ABI_VALUE_INT;
        out->u64 = normalize_int_value(type->kind, info.size,
                                       read_le_n(src, info.size));
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_VA_LIST) {
        out->kind = WEFT_ABI_VALUE_INT;
        out->u64 = read_le_n(src, 8);
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_F32) {
        out->kind = WEFT_ABI_VALUE_F32;
        out->u64 = read_le_n(src, 4);
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_F64) {
        out->kind = WEFT_ABI_VALUE_F64;
        out->u64 = read_le_n(src, 8);
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_LONG_DOUBLE) {
        out->kind = WEFT_ABI_VALUE_LONG_DOUBLE;
        rc = weft_long_double_binary128_to_x87(src, out->bytes, errbuf,
                                               errlen);
        return rc;
    }
    if (type->kind == WEFT_SIG_STRUCT || type->kind == WEFT_SIG_UNION) {
        out->kind = WEFT_ABI_VALUE_MEMORY;
        out->size = info.size;
        out->ptr = storage;
        if (info.size <= 16 && info.size > 0)
            memcpy(out->bytes, storage, info.size);
        return WEFT_OK;
    }
    set_error(errbuf, errlen, "ffi_stub: unsupported closure arg type '%s'",
              weft_sig_kind_name(type->kind));
    return WEFT_ERR_UNSUPPORTED;
}

static void zero_closure_return(const weft_stub_cif *cif, void *ret)
{
    const weft_sig_type *type = &cif->ret_type;
    weft_abi_type_info info;

    if (ret == NULL || type->kind == WEFT_SIG_VOID)
        return;
    if (weft_abi_layout_type(type, &info, NULL, 0) != WEFT_OK)
        return;
    if (is_integer_kind(type->kind) || type->kind == WEFT_SIG_VA_LIST ||
        type->kind == WEFT_SIG_F64) {
        memset(ret, 0, 8);
    } else if (type->kind == WEFT_SIG_F32) {
        memset(ret, 0, 4);
    } else if (type->kind == WEFT_SIG_LONG_DOUBLE) {
        memset(ret, 0, 16);
    } else if (type->kind == WEFT_SIG_STRUCT || type->kind == WEFT_SIG_UNION) {
        if (cif->ret_ffi->type == FFI_TYPE_STRUCT)
            memset(ret, 0, info.size);
        else
            memset(ret, 0, 8);
    }
}

static int write_closure_return(const weft_stub_cif *cif,
                                const weft_abi_value *rv,
                                void *ret,
                                char *errbuf, size_t errlen)
{
    const weft_sig_type *type = &cif->ret_type;
    weft_abi_type_info info;
    int rc;

    if (type->kind == WEFT_SIG_VOID)
        return WEFT_OK;
    rc = weft_abi_layout_type(type, &info, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (is_integer_kind(type->kind) || type->kind == WEFT_SIG_VA_LIST) {
        /* libffi closure return storage for <8-byte integers is ffi_arg. */
        uint64_t v = rv->u64;
        if (info.size < 8) {
            /* Preserve the low bits; widening to ffi_arg is required. */
            uint64_t masked = normalize_int_value(type->kind, info.size, v);
            memcpy(ret, &masked, sizeof(uint64_t));
        } else {
            memcpy(ret, &v, 8);
        }
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_F32) {
        uint32_t bits = (uint32_t)(rv->u64 & 0xFFFFFFFFULL);
        memcpy(ret, &bits, 4);
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_F64) {
        uint64_t bits = rv->u64;
        memcpy(ret, &bits, 8);
        return WEFT_OK;
    }
    if (type->kind == WEFT_SIG_LONG_DOUBLE) {
        if (rv->kind != WEFT_ABI_VALUE_LONG_DOUBLE) {
            set_error(errbuf, errlen,
                      "ffi_stub: closure D return expects LONG_DOUBLE value");
            return WEFT_ERR_INVALID;
        }
        return weft_long_double_x87_to_binary128(rv->bytes,
                                                 (unsigned char *)ret,
                                                 errbuf, errlen);
    }
    if (type->kind == WEFT_SIG_STRUCT || type->kind == WEFT_SIG_UNION) {
        const unsigned char *src = NULL;
        if (rv->kind == WEFT_ABI_VALUE_MEMORY) {
            if (rv->ptr != NULL && rv->size >= info.size)
                src = (const unsigned char *)rv->ptr;
            else if (info.size <= 16 && rv->size >= info.size)
                src = rv->bytes;
        }
        if (src == NULL) {
            set_error(errbuf, errlen,
                      "ffi_stub: closure aggregate return missing data");
            return WEFT_ERR_INVALID;
        }
        if (cif->ret_ffi->type == FFI_TYPE_STRUCT) {
            memcpy(ret, src, info.size);
        } else if (info.size < 8) {
            uint64_t v = 0;
            memcpy(&v, src, info.size);
            memcpy(ret, &v, 8);
        } else {
            memcpy(ret, src, info.size);
        }
        return WEFT_OK;
    }
    set_error(errbuf, errlen, "ffi_stub: unsupported closure return type");
    return WEFT_ERR_UNSUPPORTED;
}

static void stub_closure_trampoline(ffi_cif *cif, void *ret, void **args,
                                    void *user_data)
{
    weft_stub_closure *cl = (weft_stub_closure *)user_data;
    weft_abi_value *vals = NULL;
    weft_abi_value rv;
    char err[256];
    size_t i;
    int rc = WEFT_OK;

    (void)cif;
    if (cl == NULL)
        return;
    if (cl->cif->nargs > 0) {
        vals = (weft_abi_value *)calloc(cl->cif->nargs, sizeof(*vals));
        if (vals == NULL) {
            zero_closure_return(cl->cif, ret);
            return;
        }
    }
    err[0] = '\0';
    for (i = 0; i < cl->cif->nargs; i++) {
        rc = value_from_ffi_arg(&cl->cif->arg_types[i], args[i], &vals[i],
                                err, sizeof(err));
        if (rc != WEFT_OK) {
            free(vals);
            zero_closure_return(cl->cif, ret);
            return;
        }
    }
    memset(&rv, 0, sizeof(rv));
    err[0] = '\0';
    rc = cl->callback(cl->userdata, vals, cl->cif->nargs, &rv, err,
                      sizeof(err));
    if (rc == WEFT_OK) {
        if (write_closure_return(cl->cif, &rv, ret, err, sizeof(err)) !=
            WEFT_OK)
            zero_closure_return(cl->cif, ret);
    } else {
        zero_closure_return(cl->cif, ret);
    }
    free(vals);
}

int weft_stub_closure_create_types(const weft_sig_type *ret_type,
                                   const weft_sig_type *arg_types,
                                   size_t nargs, size_t nfixed,
                                   weft_stub_callback_fn callback,
                                   void *userdata,
                                   weft_stub_closure **out,
                                   char *errbuf, size_t errlen)
{
    weft_stub_closure *cl;
    weft_stub_cif *cif = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (ret_type == NULL || callback == NULL || out == NULL) {
        set_error(errbuf, errlen,
                  "ffi_stub: NULL ret type, callback or output");
        return WEFT_ERR_INVALID;
    }
#if !defined(FFI_CLOSURES) || !FFI_CLOSURES
    set_error(errbuf, errlen,
              "ffi_stub: libffi was built without closure support");
    return WEFT_ERR_UNSUPPORTED;
#else
    rc = weft_stub_cif_from_types_cached(ret_type, arg_types, nargs, nfixed,
                                         &cif, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    cl = (weft_stub_closure *)calloc(1, sizeof(*cl));
    if (cl == NULL) {
        weft_stub_cif_destroy(cif);
        set_error(errbuf, errlen, "ffi_stub: out of memory");
        return WEFT_ERR_NOMEM;
    }
    cl->cif = cif;
    cl->callback = callback;
    cl->userdata = userdata;
    cl->ffi_closure = (ffi_closure *)ffi_closure_alloc(sizeof(ffi_closure),
                                                       &cl->code);
    if (cl->ffi_closure == NULL || cl->code == NULL) {
        set_error(errbuf, errlen,
                  "ffi_stub: ffi_closure_alloc failed (closure unavailable)");
        if (cl->ffi_closure != NULL)
            ffi_closure_free(cl->ffi_closure);
        weft_stub_cif_destroy(cif);
        free(cl);
        return WEFT_ERR_UNSUPPORTED;
    }
    {
        ffi_status fst = ffi_prep_closure_loc(cl->ffi_closure, &cif->cif,
                                              stub_closure_trampoline, cl,
                                              cl->code);
        if (fst != FFI_OK) {
            set_error(errbuf, errlen,
                      "ffi_stub: ffi_prep_closure_loc failed with status %d",
                      (int)fst);
            ffi_closure_free(cl->ffi_closure);
            weft_stub_cif_destroy(cif);
            free(cl);
            return WEFT_ERR_UNSUPPORTED;
        }
    }
    *out = cl;
    return WEFT_OK;
#endif
}

int weft_stub_closure_create(const weft_sig_parsed *sig,
                             weft_stub_callback_fn callback,
                             void *userdata,
                             weft_stub_closure **out,
                             char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (sig == NULL || callback == NULL || out == NULL) {
        set_error(errbuf, errlen,
                  "ffi_stub: NULL signature, callback or output");
        return WEFT_ERR_INVALID;
    }
    if (sig->is_variadic) {
        set_error(errbuf, errlen,
                  "ffi_stub: closure on signature with 'V' requires a static "
                  "complete CIF via weft_stub_closure_create_types");
        return WEFT_ERR_UNSUPPORTED;
    }
    return weft_stub_closure_create_types(&sig->ret, sig->args,
                                          sig->arg_count, sig->arg_count,
                                          callback, userdata, out, errbuf,
                                          errlen);
}

int weft_stub_closure_call(weft_stub_closure *closure,
                           const weft_abi_value *args,
                           weft_abi_value *ret_out,
                           char *errbuf, size_t errlen)
{
    if (closure == NULL || closure->code == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL closure");
        return WEFT_ERR_INVALID;
    }
    return weft_stub_cif_call(closure->cif, closure->code, args, ret_out,
                              errbuf, errlen);
}

void *weft_stub_closure_entry(const weft_stub_closure *closure)
{
    return closure != NULL ? closure->code : NULL;
}

void weft_stub_closure_destroy(weft_stub_closure *closure)
{
    if (closure == NULL)
        return;
    if (closure->ffi_closure != NULL)
        ffi_closure_free(closure->ffi_closure);
    weft_stub_cif_destroy(closure->cif);
    free(closure);
}

int weft_stub_closure_create_dynamic(const weft_sig_type *ret_type,
                                     weft_stub_callback_fn callback,
                                     void *userdata,
                                     void **out_entry,
                                     char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_entry != NULL)
        *out_entry = NULL;
    (void)ret_type;
    (void)callback;
    (void)userdata;
    if (out_entry == NULL) {
        set_error(errbuf, errlen, "ffi_stub: NULL out_entry");
        return WEFT_ERR_INVALID;
    }
    set_error(errbuf, errlen,
              "ffi_stub: dynamic runtime-signature variadic closure is not "
              "supported by libffi (static CIF required); use a closure cache "
              "keyed by runtime signature or an explicit per-signature "
              "closure");
    return WEFT_ERR_UNSUPPORTED;
}
