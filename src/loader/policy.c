#define _POSIX_C_SOURCE 200809L

#include "loader/weft_loader.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define WEFT_LOADER_PATH_MAX 4096

/*
 * Built-in wrapped libraries: base runtimes with a box64 wrapped backend and
 * the X11/xcb/GL/ALSA/audio/Vulkan host-native family. libstdc++ and libgcc_s
 * have no wrapped backend and are intentionally classified as emulated.
 *
 * libxcb-render and libxcb-render-util are intentionally emulated because
 * their box64 wrapped tables are incomplete (for example libcairo requires
 * xcb_render_* symbols absent from the wrapped libxcb-render export set).
 *
 * The same table and strict matching rule (".so" optionally followed by
 * ".digits" components) lives in third_party/box64/src/box64context.c for the
 * engine's no-hook default; keep them identical (locked by the loader suite
 * direct-engine-vs-policy comparison test).
 */
static const char *const k_default_wrapped[] = {
    "libc.so",          "libm.so",          "libpthread.so",
    "libdl.so",         "librt.so",         "ld-linux-x86-64.so",
    "libresolv.so",     "libutil.so",       "libanl.so",
    "libcrypt.so",      "libnsl.so",        "libmvec.so",
    "libatomic.so",     "libbsd.so",
    "libX11.so",        "libXext.so",       "libXrender.so",
    "libXrandr.so",     "libXfixes.so",     "libXcursor.so",
    "libXi.so",         "libXinerama.so",   "libXxf86vm.so",
    "libXft.so",        "libXss.so",        "libXpm.so",
    "libXau.so",        "libXdmcp.so",      "libX11-xcb.so",
    "libXtst.so",       "libXt.so",         "libXaw.so",
    "libXcomposite.so", "libXdamage.so",    "libXpresent.so",
    "libXmu.so",        "libSM.so",         "libICE.so",
    "libxkbcommon.so",  "libxkbcommon-x11.so",
    "libxkbfile.so",    "libxkbregistry.so",
    "libxcb.so",        "libxcb-cursor.so", "libxcb-xfixes.so",
    "libxcb-shape.so",  "libxcb-shm.so",    "libxcb-randr.so",
    "libxcb-present.so", "libxcb-image.so", "libxcb-keysyms.so",
    "libxcb-xtest.so",  "libxcb-glx.so",    "libxcb-dri2.so",
    "libxcb-dri3.so",   "libxcb-icccm.so",  "libxcb-util.so",
    "libxcb-res.so",
    "libxcb-sync.so",   "libxcb-xinerama.so", "libxcb-xinput.so",
    "libxcb-xkb.so",
    "libGL.so",         "libGLX.so",        "libGLX_nvidia.so",
    "libEGL.so",        "libGLESv2.so",     "libGLU.so",
    "libOpenGL.so",     "libasound.so",     "libpulse.so",
    "libpulse-simple.so", "libpulse-mainloop-glib.so",
    "libvulkan.so",     "libtcmalloc_minimal.so",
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

/*
 * Strict versionless token match: candidate must equal tok exactly, or start
 * with tok followed by one or more ".<digits>" components up to the end.
 * This rejects "libc.so.6.bad", "libc.so.6x", "libc.so.", and similar names
 * for token "libc.so".
 */
static int versionless_token_matches(const char *tok, size_t tlen,
                                     const char *name, size_t nlen)
{
    size_t i;

    if (nlen < tlen || memcmp(name, tok, tlen) != 0)
        return 0;
    if (nlen == tlen)
        return 1;
    i = tlen;
    while (i < nlen) {
        if (name[i] != '.')
            return 0;
        i++;
        if (i >= nlen || !isdigit((unsigned char)name[i]))
            return 0;
        while (i < nlen && isdigit((unsigned char)name[i]))
            i++;
    }
    return 1;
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

static int default_wrapped_name(const char *name, size_t nlen)
{
    size_t i;

    for (i = 0; i < sizeof(k_default_wrapped) /
                        sizeof(k_default_wrapped[0]); i++) {
        const char *tok = k_default_wrapped[i];
        if (versionless_token_matches(tok, strlen(tok), name, nlen))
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
    if (policy->library_paths == policy->paths_owned)
        policy->library_paths = NULL;
    free(policy->paths_owned);
    policy->paths_owned = NULL;
    policy->initialized = 0;
}

int weft_loader_policy_init(weft_loader_policy *policy)
{
    char *paths = NULL;

    if (!policy)
        return WEFT_ERR_INVALID;

    if (policy->library_paths) {
        paths = dup_opt(policy->library_paths);
        if (!paths)
            return WEFT_ERR_NOMEM;
    }

    {
        char *old_paths = policy->paths_owned;
        policy->paths_owned = paths;
        policy->library_paths = paths;
        policy->initialized = 1;
        free(old_paths);
    }
    return WEFT_OK;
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

    if (default_wrapped_name(name, name_len))
        return WEFT_LOAD_DECISION_WRAPPED;

    return WEFT_LOAD_DECISION_EMULATED;
}

/* ------------------------------------------------------------------------- */
/* Explicit library search                                                   */
/* ------------------------------------------------------------------------- */

const char *weft_loader_default_search_paths(void)
{
    return ".:lib:lib64:x86_64:bin64:libs64"
           ":/lib/x86_64-linux-gnu"
           ":/usr/lib/x86_64-linux-gnu"
           ":/usr/x86_64-linux-gnu/lib"
           ":/usr/lib/box64-x86_64-linux-gnu"
           ":/opt/box64/lib64"
           ":/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu"
           ":/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu";
}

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

    if (!expand_origin(name_buf, nlen, origin, resolved_name,
                       sizeof(resolved_name), &resolved_len))
        return WEFT_ERR_NOT_FOUND;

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
