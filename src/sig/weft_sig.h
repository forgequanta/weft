#ifndef WEFT_SIG_H
#define WEFT_SIG_H

#include <stddef.h>

#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Hard limits to bound parser work and reject adversarial signatures. */
#define WEFT_SIG_MAX_DEPTH       32u
#define WEFT_SIG_MAX_ARRAY_COUNT 65536u
#define WEFT_SIG_MAX_ARGS        256u
#define WEFT_SIG_MAX_FIELDS      256u

typedef enum weft_sig_kind {
    WEFT_SIG_VOID = 0,
    WEFT_SIG_U8,          /* B */
    WEFT_SIG_I8,          /* b */
    WEFT_SIG_U16,         /* S */
    WEFT_SIG_I16,         /* s */
    WEFT_SIG_U32,         /* I */
    WEFT_SIG_I32,         /* i */
    WEFT_SIG_U64,         /* L */
    WEFT_SIG_I64,         /* l */
    WEFT_SIG_PTR,         /* p */
    WEFT_SIG_F32,         /* f */
    WEFT_SIG_F64,         /* d */
    WEFT_SIG_LONG_DOUBLE, /* D */
    WEFT_SIG_STRUCT,      /* H{...} */
    WEFT_SIG_UNION,       /* U{...} */
    WEFT_SIG_VAARGS,      /* V (variadic marker, not a real parameter) */
    WEFT_SIG_VA_LIST      /* A */
} weft_sig_kind;

struct weft_sig_field;

typedef struct weft_sig_type {
    weft_sig_kind kind;
    /* Repetition/array count from a trailing decimal count (default 1).
     * E.g. "i2" -> kind I32, array_count 2.
     * Not valid for VOID, VAARGS or VA_LIST (always 1 there). */
    unsigned array_count;
    struct weft_sig_field *fields; /* for STRUCT/UNION, else NULL */
    size_t field_count;
} weft_sig_type;

typedef struct weft_sig_field {
    weft_sig_type type;
} weft_sig_field;

typedef struct weft_sig_parsed {
    weft_sig_type ret;
    weft_sig_type *args;    /* fixed arguments only; excludes V marker */
    size_t arg_count;
    int is_variadic;        /* 1 if signature ends with "V" */
} weft_sig_parsed;

/*
 * Parse an NBL-style signature "<ret>F<args>".
 *
 * Returns WEFT_OK (0) on success and stores a newly allocated AST in *out.
 * On failure returns a negative weft_status code (WEFT_ERR_SIGNATURE for
 * malformed input, WEFT_ERR_UNSUPPORTED for unsupported types such as
 * C1/C2/C3 complex, WEFT_ERR_NOMEM, WEFT_ERR_INVALID for NULL arguments),
 * leaves *out NULL and, when errbuf/errlen allow, writes a human-readable
 * message. Never aborts or prints to stderr; has no global mutable state.
 *
 * Notes on grammar semantics:
 *  - A lone "v" parameter ("vFv", "iFv") denotes no parameters and is
 *    normalized to arg_count == 0. "v" mixed with other parameters is
 *    rejected.
 *  - "V" must be the last element and sets is_variadic = 1.
 *  - Trailing digits after a type denote an array/repetition count; only
 *    positive counts up to WEFT_SIG_MAX_ARRAY_COUNT are accepted.
 */
int weft_sig_parse(const char *sig, weft_sig_parsed **out,
                   char *errbuf, size_t errlen);

/* Free a parsed signature. Safe to call with NULL. */
void weft_sig_free(weft_sig_parsed *parsed);

/* Stable human-readable name for a kind; never returns NULL. */
const char *weft_sig_kind_name(weft_sig_kind kind);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_SIG_H */
