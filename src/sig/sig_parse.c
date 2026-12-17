/* NBL-style signature parser for Weft (task 3.1).
 *
 * Zero global mutable state, no abort(), no stderr output. All state lives
 * on the stack/local heap and is either returned in the AST or freed on
 * error. Callers may invoke weft_sig_parse() concurrently from multiple
 * threads.
 */
#include "sig/weft_sig.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    CTX_RETURN = 0,
    CTX_ARG,
    CTX_FIELD
} parse_ctx;

typedef struct {
    const char *s;
    size_t len;
    size_t pos;
    unsigned depth;
    char *errbuf;
    size_t errlen;
    int rc;
} parser;

static void set_error(parser *p, int rc, const char *fmt, ...)
{
    if (p->rc == WEFT_OK)
        p->rc = rc;
    if (p->errbuf != NULL && p->errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(p->errbuf, p->errlen, fmt, ap);
        va_end(ap);
    }
}

static const char *char_name(char c)
{
    if (c >= 32 && c < 127)
        return NULL;
    return "non-printable";
}

static void type_clear(weft_sig_type *t)
{
    size_t i;

    if (t == NULL)
        return;
    if (t->fields != NULL) {
        for (i = 0; i < t->field_count; i++)
            type_clear(&t->fields[i].type);
        free(t->fields);
    }
    memset(t, 0, sizeof(*t));
}

static int append_field(parser *p, weft_sig_type *parent,
                        const weft_sig_type *field_type)
{
    struct weft_sig_field *nf;
    size_t idx;

    if (parent->field_count >= WEFT_SIG_MAX_FIELDS) {
        set_error(p, WEFT_ERR_SIGNATURE,
                  "signature has too many fields (max %u)",
                  (unsigned)WEFT_SIG_MAX_FIELDS);
        return -1;
    }
    idx = parent->field_count;
    nf = (struct weft_sig_field *)realloc(parent->fields,
                                          (idx + 1) * sizeof(*nf));
    if (nf == NULL) {
        set_error(p, WEFT_ERR_NOMEM, "out of memory parsing fields");
        return -1;
    }
    parent->fields = nf;
    parent->fields[idx].type = *field_type;
    parent->field_count = idx + 1;
    return 0;
}

static int append_arg(parser *p, weft_sig_parsed *out,
                      const weft_sig_type *arg_type)
{
    weft_sig_type *na;
    size_t idx;

    if (out->arg_count >= WEFT_SIG_MAX_ARGS) {
        set_error(p, WEFT_ERR_SIGNATURE,
                  "signature has too many arguments (max %u)",
                  (unsigned)WEFT_SIG_MAX_ARGS);
        return -1;
    }
    idx = out->arg_count;
    na = (weft_sig_type *)realloc(out->args, (idx + 1) * sizeof(*na));
    if (na == NULL) {
        set_error(p, WEFT_ERR_NOMEM, "out of memory parsing arguments");
        return -1;
    }
    out->args = na;
    out->args[idx] = *arg_type;
    out->arg_count = idx + 1;
    return 0;
}

static int parse_type(parser *p, weft_sig_type *out, parse_ctx ctx);

/* Parse an optional trailing decimal repetition count. */
static int parse_array_count(parser *p, weft_sig_type *out, int *explicit_count)
{
    unsigned long value = 0;
    size_t digits = 0;

    *explicit_count = 0;
    if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9')
        return 0;

    *explicit_count = 1;
    while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
        unsigned d = (unsigned)(p->s[p->pos] - '0');
        if (value > WEFT_SIG_MAX_ARRAY_COUNT) {
            set_error(p, WEFT_ERR_SIGNATURE,
                      "array count overflow at offset %zu", p->pos);
            return -1;
        }
        value = value * 10u + d;
        if (value > WEFT_SIG_MAX_ARRAY_COUNT) {
            set_error(p, WEFT_ERR_SIGNATURE,
                      "array count too large at offset %zu (max %u)",
                      p->pos, (unsigned)WEFT_SIG_MAX_ARRAY_COUNT);
            return -1;
        }
        digits++;
        p->pos++;
    }
    if (digits == 0 || value == 0) {
        set_error(p, WEFT_ERR_SIGNATURE,
                  "array count must be positive at offset %zu", p->pos);
        return -1;
    }
    out->array_count = (unsigned)value;
    return 0;
}

static int parse_struct_or_union(parser *p, weft_sig_type *out)
{
    char close;
    int rc;

    out->kind = (p->s[p->pos] == 'H') ? WEFT_SIG_STRUCT : WEFT_SIG_UNION;
    out->array_count = 1;
    out->fields = NULL;
    out->field_count = 0;
    p->pos++;

    if (p->pos >= p->len || p->s[p->pos] != '{') {
        if (p->pos < p->len)
            set_error(p, WEFT_ERR_SIGNATURE,
                      "expected '{' after '%c' at offset %zu",
                      out->kind == WEFT_SIG_STRUCT ? 'H' : 'U', p->pos);
        else
            set_error(p, WEFT_ERR_SIGNATURE,
                      "unexpected end of signature after '%c'",
                      out->kind == WEFT_SIG_STRUCT ? 'H' : 'U');
        return -1;
    }
    p->pos++;

    if (p->pos < p->len && p->s[p->pos] == '}') {
        set_error(p, WEFT_ERR_SIGNATURE,
                  "empty %s at offset %zu",
                  out->kind == WEFT_SIG_STRUCT ? "struct" : "union",
                  p->pos);
        return -1;
    }

    if (p->depth >= WEFT_SIG_MAX_DEPTH) {
        set_error(p, WEFT_ERR_SIGNATURE,
                  "struct/union nesting exceeds maximum depth %u",
                  (unsigned)WEFT_SIG_MAX_DEPTH);
        return -1;
    }
    p->depth++;

    close = '}';
    for (;;) {
        weft_sig_type field_type;

        if (p->pos >= p->len) {
            set_error(p, WEFT_ERR_SIGNATURE,
                      "unterminated %s: missing '%c'",
                      out->kind == WEFT_SIG_STRUCT ? "struct" : "union",
                      close);
            p->depth--;
            return -1;
        }
        if (p->s[p->pos] == close) {
            p->pos++;
            break;
        }

        memset(&field_type, 0, sizeof(field_type));
        rc = parse_type(p, &field_type, CTX_FIELD);
        if (rc != WEFT_OK) {
            type_clear(&field_type);
            p->depth--;
            return -1;
        }
        if (field_type.kind == WEFT_SIG_VOID ||
            field_type.kind == WEFT_SIG_VAARGS ||
            field_type.kind == WEFT_SIG_VA_LIST) {
            set_error(p, WEFT_ERR_SIGNATURE,
                      "invalid %s field type at offset %zu",
                      weft_sig_kind_name(field_type.kind), p->pos);
            type_clear(&field_type);
            p->depth--;
            return -1;
        }
        if (append_field(p, out, &field_type) != 0) {
            type_clear(&field_type);
            p->depth--;
            return -1;
        }
    }

    p->depth--;
    return WEFT_OK;
}

static int parse_type(parser *p, weft_sig_type *out, parse_ctx ctx)
{
    char c;
    int explicit_count = 0;
    int rc;

    memset(out, 0, sizeof(*out));
    out->array_count = 1;

    if (p->pos >= p->len) {
        set_error(p, WEFT_ERR_SIGNATURE, "unexpected end of signature");
        return -1;
    }

    c = p->s[p->pos];
    switch (c) {
    case 'v': out->kind = WEFT_SIG_VOID; break;
    case 'B': out->kind = WEFT_SIG_U8; break;
    case 'b': out->kind = WEFT_SIG_I8; break;
    case 'S': out->kind = WEFT_SIG_U16; break;
    case 's': out->kind = WEFT_SIG_I16; break;
    case 'I': out->kind = WEFT_SIG_U32; break;
    case 'i': out->kind = WEFT_SIG_I32; break;
    case 'L': out->kind = WEFT_SIG_U64; break;
    case 'l': out->kind = WEFT_SIG_I64; break;
    case 'p': out->kind = WEFT_SIG_PTR; break;
    case 'f': out->kind = WEFT_SIG_F32; break;
    case 'd': out->kind = WEFT_SIG_F64; break;
    case 'D': out->kind = WEFT_SIG_LONG_DOUBLE; break;
    case 'A': out->kind = WEFT_SIG_VA_LIST; break;
    case 'V': out->kind = WEFT_SIG_VAARGS; break;
    case 'H':
    case 'U':
        rc = parse_struct_or_union(p, out);
        if (rc != WEFT_OK)
            return rc;
        if (ctx == CTX_RETURN) {
            /* fall through to suffix handling below */
        }
        break;
    case 'C': {
        char which = (p->pos + 1 < p->len) ? p->s[p->pos + 1] : '\0';
        set_error(p, WEFT_ERR_UNSUPPORTED,
                  "complex type 'C%c' is not supported (offset %zu)",
                  (which >= 32 && which < 127) ? which : '?', p->pos);
        return -1;
    }
    case 'F':
        set_error(p, WEFT_ERR_SIGNATURE,
                  "unexpected 'F' at offset %zu%s", p->pos,
                  ctx == CTX_RETURN ? " (missing return type?)" : "");
        return -1;
    default: {
        const char *nh = char_name(c);
        if (nh != NULL)
            set_error(p, WEFT_ERR_SIGNATURE,
                      "unknown type (%s) at offset %zu", nh, p->pos);
        else
            set_error(p, WEFT_ERR_SIGNATURE,
                      "unknown type '%c' at offset %zu", c, p->pos);
        return -1;
    }
    }

    if (c != 'H' && c != 'U')
        p->pos++;

    /* Trailing decimal repetition/array count. */
    if (parse_array_count(p, out, &explicit_count) != 0) {
        type_clear(out);
        return -1;
    }

    if (explicit_count) {
        if (out->kind == WEFT_SIG_VOID || out->kind == WEFT_SIG_VAARGS ||
            out->kind == WEFT_SIG_VA_LIST) {
            set_error(p, WEFT_ERR_SIGNATURE,
                      "array count is not valid on type '%s'",
                      weft_sig_kind_name(out->kind));
            type_clear(out);
            return -1;
        }
        if (ctx == CTX_RETURN) {
            set_error(p, WEFT_ERR_SIGNATURE,
                      "array count is not valid on return type");
            type_clear(out);
            return -1;
        }
        if (ctx == CTX_ARG) {
            set_error(p, WEFT_ERR_SIGNATURE,
                      "array count is only valid on struct/union fields");
            type_clear(out);
            return -1;
        }
    }

    if (out->kind == WEFT_SIG_VOID && ctx == CTX_FIELD) {
        set_error(p, WEFT_ERR_SIGNATURE,
                  "void is not a valid struct/union field type");
        type_clear(out);
        return -1;
    }
    if (out->kind == WEFT_SIG_VAARGS && ctx != CTX_ARG) {
        set_error(p, WEFT_ERR_SIGNATURE,
                  "'V' (variadic) is only valid at the end of an argument list");
        type_clear(out);
        return -1;
    }
    if (out->kind == WEFT_SIG_VA_LIST && ctx == CTX_FIELD) {
        set_error(p, WEFT_ERR_SIGNATURE,
                  "va_list is not a valid struct/union field type");
        type_clear(out);
        return -1;
    }
    if (out->kind == WEFT_SIG_VAARGS && ctx == CTX_ARG) {
        if (explicit_count) {
            set_error(p, WEFT_ERR_SIGNATURE,
                      "array count is not valid on 'V'");
            type_clear(out);
            return -1;
        }
    }
    return WEFT_OK;
}

static void parsed_clear(weft_sig_parsed *parsed)
{
    size_t i;

    if (parsed == NULL)
        return;
    type_clear(&parsed->ret);
    if (parsed->args != NULL) {
        for (i = 0; i < parsed->arg_count; i++)
            type_clear(&parsed->args[i]);
        free(parsed->args);
    }
    memset(parsed, 0, sizeof(*parsed));
}

int weft_sig_parse(const char *sig, weft_sig_parsed **out,
                   char *errbuf, size_t errlen)
{
    parser p;
    weft_sig_parsed *parsed;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (out == NULL) {
        if (errbuf != NULL && errlen > 0)
            snprintf(errbuf, errlen, "output pointer is NULL");
        return WEFT_ERR_INVALID;
    }
    if (sig == NULL) {
        if (errbuf != NULL && errlen > 0)
            snprintf(errbuf, errlen, "signature is NULL");
        return WEFT_ERR_INVALID;
    }

    memset(&p, 0, sizeof(p));
    p.s = sig;
    p.len = strlen(sig);
    p.pos = 0;
    p.depth = 0;
    p.errbuf = errbuf;
    p.errlen = errlen;
    p.rc = WEFT_OK;

    if (p.len == 0) {
        set_error(&p, WEFT_ERR_SIGNATURE, "signature is empty");
        return p.rc;
    }

    parsed = (weft_sig_parsed *)calloc(1, sizeof(*parsed));
    if (parsed == NULL) {
        set_error(&p, WEFT_ERR_NOMEM, "out of memory parsing signature");
        return p.rc;
    }

    rc = parse_type(&p, &parsed->ret, CTX_RETURN);
    if (rc != WEFT_OK)
        goto fail;
    if (parsed->ret.kind == WEFT_SIG_VA_LIST) {
        set_error(&p, WEFT_ERR_SIGNATURE,
                  "va_list 'A' is not a valid return type");
        goto fail;
    }

    if (p.pos >= p.len || p.s[p.pos] != 'F') {
        if (p.pos < p.len)
            set_error(&p, WEFT_ERR_SIGNATURE,
                      "expected 'F' between return and argument types at offset %zu (got '%c')",
                      p.pos, p.s[p.pos]);
        else
            set_error(&p, WEFT_ERR_SIGNATURE,
                      "missing 'F' separator between return and argument types");
        goto fail;
    }
    p.pos++; /* consume 'F' */

    while (p.pos < p.len) {
        weft_sig_type arg;

        if (p.s[p.pos] == 'V') {
            size_t vpos = p.pos;
            p.pos++;
            if (p.pos < p.len && p.s[p.pos] >= '0' && p.s[p.pos] <= '9') {
                set_error(&p, WEFT_ERR_SIGNATURE,
                          "array count is not valid on 'V' at offset %zu", vpos);
                goto fail;
            }
            if (p.pos != p.len) {
                set_error(&p, WEFT_ERR_SIGNATURE,
                          "'V' must be the final element of a signature%s",
                          parsed->is_variadic ? " (duplicate 'V')" : "");
                goto fail;
            }
            parsed->is_variadic = 1;
            break;
        }

        memset(&arg, 0, sizeof(arg));
        rc = parse_type(&p, &arg, CTX_ARG);
        if (rc != WEFT_OK) {
            type_clear(&arg);
            goto fail;
        }

        if (arg.kind == WEFT_SIG_VOID) {
            /* "v" is allowed only as the sole parameter. */
            if (parsed->arg_count != 0 || p.pos != p.len) {
                set_error(&p, WEFT_ERR_SIGNATURE,
                          "'v' is only valid as the return type or sole parameter at offset %zu",
                          p.pos);
                type_clear(&arg);
                goto fail;
            }
            type_clear(&arg);
            break;
        }
        if (arg.kind == WEFT_SIG_VA_LIST && p.pos != p.len) {
            set_error(&p, WEFT_ERR_SIGNATURE,
                      "'A' (va_list) must be the final argument");
            type_clear(&arg);
            goto fail;
        }

        if (append_arg(&p, parsed, &arg) != 0) {
            type_clear(&arg);
            goto fail;
        }
    }

    if (p.pos != p.len) {
        set_error(&p, WEFT_ERR_SIGNATURE,
                  "unexpected trailing characters at offset %zu", p.pos);
        goto fail;
    }

    *out = parsed;
    return WEFT_OK;

fail:
    parsed_clear(parsed);
    free(parsed);
    return p.rc != WEFT_OK ? p.rc : WEFT_ERR_SIGNATURE;
}

void weft_sig_free(weft_sig_parsed *parsed)
{
    if (parsed == NULL)
        return;
    parsed_clear(parsed);
    free(parsed);
}

const char *weft_sig_kind_name(weft_sig_kind kind)
{
    switch (kind) {
    case WEFT_SIG_VOID: return "void";
    case WEFT_SIG_U8: return "u8";
    case WEFT_SIG_I8: return "i8";
    case WEFT_SIG_U16: return "u16";
    case WEFT_SIG_I16: return "i16";
    case WEFT_SIG_U32: return "u32";
    case WEFT_SIG_I32: return "i32";
    case WEFT_SIG_U64: return "u64";
    case WEFT_SIG_I64: return "i64";
    case WEFT_SIG_PTR: return "ptr";
    case WEFT_SIG_F32: return "f32";
    case WEFT_SIG_F64: return "f64";
    case WEFT_SIG_LONG_DOUBLE: return "long_double";
    case WEFT_SIG_STRUCT: return "struct";
    case WEFT_SIG_UNION: return "union";
    case WEFT_SIG_VAARGS: return "vaargs";
    case WEFT_SIG_VA_LIST: return "va_list";
    default: return "unknown";
    }
}
