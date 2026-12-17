#define _POSIX_C_SOURCE 200809L

#include "loader/weft_loader.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define WEFT_LOADER_PATH_MAX 4096

/* Built-in default wrapped libraries (versionless tokens match .so.N). */
static const char *const k_default_system_wrapped[] = {
    "libc.so",           "libm.so",         "libpthread.so",
    "libdl.so",          "librt.so",        "libgcc_s.so",
    "ld-linux-x86-64.so", "libstdc++.so",   "libresolv.so",
    "libutil.so",        "libanl.so",       "libcrypt.so",
    "libnsl.so",         "libmvec.so",      "libatomic.so",
};

/*
 * X11/GL/ALSA are wrapped by default, but deliberately configurable through
 * optional_wrapped / optional_emulated or the forced lists.
 */
static const char *const k_default_optional_wrapped[] = {
    "libX11.so",    "libXext.so",    "libXrender.so", "libXrandr.so",
    "libXfixes.so", "libXcursor.so", "libXi.so",      "libXinerama.so",
    "libGL.so",     "libGLX.so",     "libEGL.so",     "libGLESv2.so",
    "libGLU.so",    "libOpenGL.so",  "libasound.so",
};

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static void clear_err(char *errbuf, size_t errlen)
{
    if (errbuf && errlen)
        errbuf[0] = '\0';
}

static void set_err(char *errbuf, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (!errbuf || errlen == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(errbuf, errlen, fmt, ap);
    va_end(ap);
    errbuf[errlen - 1] = '\0';
}

static char *dup_opt(const char *s)
{
    size_t len;
    char *copy;

    if (!s)
        return NULL;
    len = strlen(s);
    copy = (char *)malloc(len + 1);
    if (!copy)
        return NULL;
    memcpy(copy, s, len + 1);
    return copy;
}

static int span_eq(const char *a, size_t alen, const char *b, size_t blen)
{
    return alen == blen && memcmp(a, b, alen) == 0;
}

/*
 * If name ends with ".so" optionally followed by one or more ".digits"
 * version components, return 1 and set *out_len to the length including
 * ".so" (i.e. with the version suffix stripped). Otherwise return 0.
 */
static int strip_so_version(const char *name, size_t len, size_t *out_len)
{
    size_t i;

    *out_len = len;
    for (i = 0; i + 3 <= len; i++) {
        if (name[i] == '.' && name[i + 1] == 's' && name[i + 2] == 'o') {
            size_t j = i + 3;
            int ok = 1;

            if (j == len) {
                *out_len = j;
                return 1;
            }
            while (j < len) {
                if (name[j] != '.') {
                    ok = 0;
                    break;
                }
                j++;
                if (j >= len || !isdigit((unsigned char)name[j])) {
                    ok = 0;
                    break;
                }
                while (j < len && isdigit((unsigned char)name[j]))
                    j++;
            }
            if (ok) {
                *out_len = i + 3;
                return 1;
            }
        }
    }
    return 0;
}

/*
 * Match a configured token against a library basename.
 *
 * Exact soname matches always win. A versioned token ("libfoo.so.1") matches
 * that exact name or a longer versioned candidate on a '.' component boundary
 * ("libfoo.so.1.2"), never "libfoo.so.10". A versionless token ("libfoo.so")
 * matches the name with any ".so.<version>" suffix removed. A bare stem token
 * ("libfoo") matches exactly the part before ".so", so it matches "libfoo.so"
 * and "libfoo.so.1" but not "libfoobar.so.1".
 */
static int token_matches(const char *tok, size_t tlen,
                         const char *lib, size_t llen)
{
    size_t tok_stripped, lib_stripped;
    int tok_has_so, lib_has_so;

    if (span_eq(tok, tlen, lib, llen))
        return 1;

    tok_has_so = strip_so_version(tok, tlen, &tok_stripped);
    lib_has_so = strip_so_version(lib, llen, &lib_stripped);

    /*
     * Versioned token ("libfoo.so.3"): exact match handled above, or match a
     * longer versioned candidate on a '.' component boundary
     * ("libfoo.so.3.1"), never "libfoo.so.30".
     */
    if (tok_has_so && tok_stripped < tlen) {
        if (llen > tlen && memcmp(tok, lib, tlen) == 0 && lib[tlen] == '.')
            return 1;
        return 0;
    }

    if (tok_has_so) {
        /* Token like "libfoo.so": match candidate's versionless form. */
        if (lib_has_so && span_eq(tok, tok_stripped, lib, lib_stripped))
            return 1;
        return 0;
    }

    /* Bare stem token like "libfoo": match candidate part before ".so". */
    if (lib_has_so) {
        size_t stem_len = lib_stripped >= 3 ? lib_stripped - 3 : 0;
        if (stem_len > 0 && span_eq(tok, tlen, lib, stem_len))
            return 1;
    }
    return 0;
}

static int next_name_token(const char *s, size_t *pos,
                           const char **tok, size_t *tlen)
{
    size_t i = *pos;

    while (s[i] && (s[i] == ':' || s[i] == ',' ||
                    isspace((unsigned char)s[i])))
        i++;
    if (!s[i]) {
        *pos = i;
        return 0;
    }
    {
        size_t start = i;
        while (s[i] && s[i] != ':' && s[i] != ',' &&
               !isspace((unsigned char)s[i]))
            i++;
        *tok = s + start;
        *tlen = i - start;
        *pos = i;
        return 1;
    }
}

static int next_path_entry(const char *s, size_t *pos,
                           const char **tok, size_t *tlen)
{
    size_t i = *pos;

    while (s[i]) {
        size_t start = i;
        size_t end;

        while (s[i] && s[i] != ':')
            i++;
        end = i;
        if (s[i] == ':')
            i++;
        while (start < end && isspace((unsigned char)s[start]))
            start++;
        while (end > start && isspace((unsigned char)s[end - 1]))
            end--;
        if (end > start) {
            *tok = s + start;
            *tlen = end - start;
            *pos = i;
            return 1;
        }
    }
    *pos = i;
    return 0;
}

static int validate_name_list(const char *list)
{
    size_t pos = 0;
    const char *tok;
    size_t tlen;

    if (!list)
        return 1;
    while (next_name_token(list, &pos, &tok, &tlen)) {
        if (tlen == 0)
            continue;
        /* Forced/optional list entries are library names, not paths. */
        if (memchr(tok, '/', tlen) != NULL)
            return 0;
    }
    return 1;
}

static int names_conflict(const char *list_a, const char *list_b)
{
    size_t pa = 0, pb = 0;
    const char *ta, *tb;
    size_t tla, tlb;

    if (!list_a || !list_b)
        return 0;
    while (next_name_token(list_a, &pa, &ta, &tla)) {
        pb = 0;
        while (next_name_token(list_b, &pb, &tb, &tlb)) {
            if (token_matches(ta, tla, tb, tlb) ||
                token_matches(tb, tlb, ta, tla))
                return 1;
        }
    }
    return 0;
}

static int list_has_library(const char *list, const char *name, size_t nlen)
{
    size_t pos = 0;
    const char *tok;
    size_t tlen;

    if (!list)
        return 0;
    while (next_name_token(list, &pos, &tok, &tlen)) {
        if (token_matches(tok, tlen, name, nlen))
            return 1;
    }
    return 0;
}

static int table_has_library(const char *const *table, size_t count,
                             const char *name, size_t nlen)
{
    size_t i;

    for (i = 0; i < count; i++) {
        if (token_matches(table[i], strlen(table[i]), name, nlen))
            return 1;
    }
    return 0;
}

/*
 * Trim a library argument and extract its basename without allocating.
 * Returns 1 on success, 0 if empty or a trailing path separator.
 */
static int extract_basename(const char *library,
                            const char **name, size_t *name_len)
{
    const char *start = library;
    const char *end;
    const char *slash;
    const char *base;

    while (*start && isspace((unsigned char)*start))
        start++;
    end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1]))
        end--;
    if (end == start)
        return 0;

    slash = NULL;
    {
        const char *p;
        for (p = start; p < end; p++) {
            if (*p == '/')
                slash = p;
        }
    }
    base = slash ? slash + 1 : start;
    if (base >= end)
        return 0;
    *name = base;
    *name_len = (size_t)(end - base);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Policy lifecycle                                                          */
/* ------------------------------------------------------------------------- */

void weft_loader_policy_free(weft_loader_policy *policy)
{
    if (!policy)
        return;
    /* Clear public fields that alias policy-owned copies before freeing. */
    if (policy->library_paths == policy->paths_owned)
        policy->library_paths = NULL;
    if (policy->forced_wrapped == policy->forced_wrapped_owned)
        policy->forced_wrapped = NULL;
    if (policy->forced_emulated == policy->forced_emulated_owned)
        policy->forced_emulated = NULL;
    if (policy->optional_wrapped == policy->optional_wrapped_owned)
        policy->optional_wrapped = NULL;
    if (policy->optional_emulated == policy->optional_emulated_owned)
        policy->optional_emulated = NULL;

    free(policy->paths_owned);
    free(policy->forced_wrapped_owned);
    free(policy->forced_emulated_owned);
    free(policy->optional_wrapped_owned);
    free(policy->optional_emulated_owned);
    policy->paths_owned = NULL;
    policy->forced_wrapped_owned = NULL;
    policy->forced_emulated_owned = NULL;
    policy->optional_wrapped_owned = NULL;
    policy->optional_emulated_owned = NULL;
    policy->initialized = 0;
}

int weft_loader_policy_init(weft_loader_policy *policy)
{
    char *paths = NULL;
    char *forced_wrapped = NULL;
    char *forced_emulated = NULL;
    char *optional_wrapped = NULL;
    char *optional_emulated = NULL;

    if (!policy)
        return WEFT_ERR_INVALID;

    /*
     * Snapshot the current public fields into fresh owned copies before
     * touching any existing state. On first init these are caller strings; on
     * re-init they may be previous owned copies (which remain alive until the
     * new configuration commits) or caller replacements. On any failure the
     * old configuration is left fully intact.
     */
    if (policy->library_paths) {
        paths = dup_opt(policy->library_paths);
        if (!paths)
            goto nomem;
    }
    if (policy->forced_wrapped) {
        forced_wrapped = dup_opt(policy->forced_wrapped);
        if (!forced_wrapped)
            goto nomem;
    }
    if (policy->forced_emulated) {
        forced_emulated = dup_opt(policy->forced_emulated);
        if (!forced_emulated)
            goto nomem;
    }
    if (policy->optional_wrapped) {
        optional_wrapped = dup_opt(policy->optional_wrapped);
        if (!optional_wrapped)
            goto nomem;
    }
    if (policy->optional_emulated) {
        optional_emulated = dup_opt(policy->optional_emulated);
        if (!optional_emulated)
            goto nomem;
    }

    if (!validate_name_list(forced_wrapped) ||
        !validate_name_list(forced_emulated) ||
        !validate_name_list(optional_wrapped) ||
        !validate_name_list(optional_emulated)) {
        free(paths);
        free(forced_wrapped);
        free(forced_emulated);
        free(optional_wrapped);
        free(optional_emulated);
        return WEFT_ERR_INVALID;
    }

    if (names_conflict(forced_wrapped, forced_emulated)) {
        free(paths);
        free(forced_wrapped);
        free(forced_emulated);
        free(optional_wrapped);
        free(optional_emulated);
        return WEFT_ERR_CONFLICT;
    }

    /*
     * Commit atomically: redirect public fields to the new owned copies before
     * releasing old owned copies, then free old copies. Re-init failure paths
     * above never modify policy state.
     */
    {
        char *old_paths = policy->paths_owned;
        char *old_forced_wrapped = policy->forced_wrapped_owned;
        char *old_forced_emulated = policy->forced_emulated_owned;
        char *old_optional_wrapped = policy->optional_wrapped_owned;
        char *old_optional_emulated = policy->optional_emulated_owned;

        policy->paths_owned = paths;
        policy->forced_wrapped_owned = forced_wrapped;
        policy->forced_emulated_owned = forced_emulated;
        policy->optional_wrapped_owned = optional_wrapped;
        policy->optional_emulated_owned = optional_emulated;

        policy->library_paths = paths;
        policy->forced_wrapped = forced_wrapped;
        policy->forced_emulated = forced_emulated;
        policy->optional_wrapped = optional_wrapped;
        policy->optional_emulated = optional_emulated;
        policy->initialized = 1;

        free(old_paths);
        free(old_forced_wrapped);
        free(old_forced_emulated);
        free(old_optional_wrapped);
        free(old_optional_emulated);
    }
    return WEFT_OK;

nomem:
    free(paths);
    free(forced_wrapped);
    free(forced_emulated);
    free(optional_wrapped);
    free(optional_emulated);
    return WEFT_ERR_NOMEM;
}

/* ------------------------------------------------------------------------- */
/* Classification                                                            */
/* ------------------------------------------------------------------------- */

weft_load_decision weft_loader_decide(const weft_loader_policy *policy,
                                      const char *library,
                                      int *allow_fallback,
                                      char *errbuf, size_t errlen)
{
    const char *name;
    size_t name_len;

    if (allow_fallback)
        *allow_fallback = 0;
    clear_err(errbuf, errlen);

    if (!policy) {
        set_err(errbuf, errlen, "weft_loader_decide: policy is NULL");
        return WEFT_LOAD_DECISION_ERROR;
    }
    if (!policy->initialized) {
        set_err(errbuf, errlen,
                "weft_loader_decide: policy is not initialized");
        return WEFT_LOAD_DECISION_ERROR;
    }
    if (!library) {
        set_err(errbuf, errlen, "weft_loader_decide: library name is NULL");
        return WEFT_LOAD_DECISION_ERROR;
    }
    if (!extract_basename(library, &name, &name_len)) {
        set_err(errbuf, errlen,
                "weft_loader_decide: library name is empty or has no basename");
        return WEFT_LOAD_DECISION_ERROR;
    }

    /* Precedence: forced lists first, then optional lists, then defaults. */
    if (list_has_library(policy->forced_emulated_owned, name, name_len))
        return WEFT_LOAD_DECISION_EMULATED;
    if (list_has_library(policy->forced_wrapped_owned, name, name_len)) {
        if (allow_fallback)
            *allow_fallback =
                policy->allow_wrapped_fallback_emulated ? 1 : 0;
        return WEFT_LOAD_DECISION_WRAPPED;
    }
    if (list_has_library(policy->optional_emulated_owned, name, name_len))
        return WEFT_LOAD_DECISION_EMULATED;
    if (list_has_library(policy->optional_wrapped_owned, name, name_len)) {
        if (allow_fallback)
            *allow_fallback =
                policy->allow_wrapped_fallback_emulated ? 1 : 0;
        return WEFT_LOAD_DECISION_WRAPPED;
    }
    if (table_has_library(k_default_system_wrapped,
                          sizeof(k_default_system_wrapped) /
                              sizeof(k_default_system_wrapped[0]),
                          name, name_len) ||
        table_has_library(k_default_optional_wrapped,
                          sizeof(k_default_optional_wrapped) /
                              sizeof(k_default_optional_wrapped[0]),
                          name, name_len)) {
        if (allow_fallback)
            *allow_fallback =
                policy->allow_wrapped_fallback_emulated ? 1 : 0;
        return WEFT_LOAD_DECISION_WRAPPED;
    }

    return WEFT_LOAD_DECISION_EMULATED;
}

weft_loader_fallback weft_loader_symbol_missing(const weft_loader_policy *policy,
                                                const char *library,
                                                const char *symbol,
                                                char *errbuf, size_t errlen)
{
    weft_load_decision decision;

    clear_err(errbuf, errlen);

    if (!policy) {
        set_err(errbuf, errlen,
                "weft_loader_symbol_missing: policy is NULL");
        return WEFT_LOADER_FALLBACK_ERROR;
    }
    if (!policy->initialized) {
        set_err(errbuf, errlen,
                "weft_loader_symbol_missing: policy is not initialized");
        return WEFT_LOADER_FALLBACK_ERROR;
    }
    if (!library || !library[0]) {
        set_err(errbuf, errlen,
                "weft_loader_symbol_missing: library name is NULL or empty");
        return WEFT_LOADER_FALLBACK_ERROR;
    }
    if (!symbol || !symbol[0]) {
        set_err(errbuf, errlen,
                "weft_loader_symbol_missing: symbol name is NULL or empty");
        return WEFT_LOADER_FALLBACK_ERROR;
    }

    decision = weft_loader_decide(policy, library, NULL, errbuf, errlen);
    if (decision == WEFT_LOAD_DECISION_ERROR)
        return WEFT_LOADER_FALLBACK_ERROR;

    if (decision != WEFT_LOAD_DECISION_WRAPPED) {
        set_err(errbuf, errlen,
                "library '%s' is emulated; wrapped symbol '%s' is not "
                "applicable",
                library, symbol);
        return WEFT_LOADER_FALLBACK_ERROR;
    }

    if (!policy->allow_wrapped_fallback_emulated) {
        set_err(errbuf, errlen,
                "wrapped library '%s' is missing symbol '%s'; emulated "
                "fallback is disabled",
                library, symbol);
        return WEFT_LOADER_FALLBACK_ERROR;
    }

    set_err(errbuf, errlen,
            "wrapped library '%s' is missing symbol '%s'; falling back to "
            "emulated",
            library, symbol);
    return WEFT_LOADER_FALLBACK_EMULATED;
}

/* ------------------------------------------------------------------------- */
/* Explicit library search                                                   */
/* ------------------------------------------------------------------------- */

static int is_regular_file(const char *path)
{
    struct stat st;

    if (!path || !path[0])
        return 0;
    if (stat(path, &st) != 0)
        return 0;
    return S_ISREG(st.st_mode) ? 1 : 0;
}

static int copy_result(char *outbuf, size_t outlen, const char *path)
{
    size_t len = strlen(path);

    if (len + 1 > outlen) {
        if (outlen > 0)
            outbuf[0] = '\0';
        return WEFT_ERR_NOMEM;
    }
    memcpy(outbuf, path, len + 1);
    return WEFT_OK;
}

/*
 * Expand $ORIGIN and ${ORIGIN} in a path entry. Returns 1 on success, 0 if
 * expansion is required but origin is NULL or the result would overflow.
 */
static int expand_origin(const char *entry, size_t entry_len,
                         const char *origin,
                         char *out, size_t outcap, size_t *out_len)
{
    size_t i = 0, o = 0;

    while (i < entry_len) {
        int is_origin = 0;
        size_t skip = 0;

        if (entry_len - i >= 9 && memcmp(entry + i, "${ORIGIN}", 9) == 0) {
            is_origin = 1;
            skip = 9;
        } else if (entry_len - i >= 7 &&
                   memcmp(entry + i, "$ORIGIN", 7) == 0) {
            is_origin = 1;
            skip = 7;
        }

        if (is_origin) {
            size_t olen;
            /* NULL and empty origin are both treated as not provided. */
            if (!origin || origin[0] == '\0')
                return 0;
            olen = strlen(origin);
            if (o + olen >= outcap)
                return 0;
            memcpy(out + o, origin, olen);
            o += olen;
            i += skip;
        } else {
            if (o + 1 >= outcap)
                return 0;
            out[o++] = entry[i++];
        }
    }
    if (o >= outcap)
        return 0;
    out[o] = '\0';
    *out_len = o;
    return 1;
}

int weft_loader_find_library(const char *library_paths,
                             const char *soname,
                             const char *origin,
                             char *outbuf, size_t outlen)
{
    char name_buf[WEFT_LOADER_PATH_MAX];
    char resolved_name[WEFT_LOADER_PATH_MAX];
    const char *nstart;
    const char *nend;
    size_t nlen;
    size_t resolved_len = 0;
    size_t pos = 0;
    const char *entry;
    size_t elen;

    if (outbuf && outlen > 0)
        outbuf[0] = '\0';
    if (!outbuf || outlen == 0 || !soname)
        return WEFT_ERR_INVALID;

    nstart = soname;
    while (*nstart && isspace((unsigned char)*nstart))
        nstart++;
    nend = nstart + strlen(nstart);
    while (nend > nstart && isspace((unsigned char)nend[-1]))
        nend--;
    nlen = (size_t)(nend - nstart);
    if (nlen == 0 || nlen >= sizeof(name_buf))
        return WEFT_ERR_INVALID;
    memcpy(name_buf, nstart, nlen);
    name_buf[nlen] = '\0';

    /*
     * Expand $ORIGIN/${ORIGIN} in the soname before deciding whether it is a
     * direct path. Missing/empty origin or overflow makes such a name
     * unresolvable instead of silently resolving against '/' or the cwd.
     */
    if (!expand_origin(name_buf, nlen, origin, resolved_name,
                       sizeof(resolved_name), &resolved_len))
        return WEFT_ERR_NOT_FOUND;

    /* A resolved soname containing '/' is a direct path; no path search. */
    if (strchr(resolved_name, '/') != NULL) {
        if (is_regular_file(resolved_name))
            return copy_result(outbuf, outlen, resolved_name);
        return WEFT_ERR_NOT_FOUND;
    }

    if (!library_paths || !library_paths[0])
        return WEFT_ERR_NOT_FOUND;

    while (next_path_entry(library_paths, &pos, &entry, &elen)) {
        char dir[WEFT_LOADER_PATH_MAX];
        char candidate[WEFT_LOADER_PATH_MAX];
        size_t dlen;
        int written;

        if (!expand_origin(entry, elen, origin, dir, sizeof(dir), &dlen))
            continue;
        if (dlen == 0)
            continue;

        if (dir[dlen - 1] == '/')
            written = snprintf(candidate, sizeof(candidate), "%s%s", dir,
                               resolved_name);
        else
            written = snprintf(candidate, sizeof(candidate), "%s/%s", dir,
                               resolved_name);
        if (written < 0 || (size_t)written >= sizeof(candidate))
            continue;

        if (is_regular_file(candidate))
            return copy_result(outbuf, outlen, candidate);
    }

    return WEFT_ERR_NOT_FOUND;
}
