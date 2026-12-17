#ifndef WEFT_LOADER_H
#define WEFT_LOADER_H

/*
 * Weft loader policy module (pure data decisions, no global state).
 *
 * The policy module decides whether a DT_NEEDED / soname library is loaded as
 * a wrapped host native library or as an emulated x86_64 library, and resolves
 * library paths strictly from explicitly configured search directories.
 *
 * It never reads or modifies the process environment (LD_LIBRARY_PATH,
 * LD_PRELOAD, BOX64_*), never writes to stdout/stderr, and never aborts.
 * Decision functions are re-entrant/thread-safe for a const policy instance.
 */

#include <stddef.h>

#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WEFT_LOAD_DECISION_ERROR = -1,
    WEFT_LOAD_DECISION_EMULATED = 0,
    WEFT_LOAD_DECISION_WRAPPED = 1
} weft_load_decision;

typedef enum {
    WEFT_LOADER_FALLBACK_ERROR = 0,
    WEFT_LOADER_FALLBACK_EMULATED = 1
} weft_loader_fallback;

/*
 * Policy configuration + internal owned copies.
 *
 * Fill the const char * fields, then call weft_loader_policy_init().
 * On success init() validates and copies the strings and redirects the public
 * const char * fields to those policy-owned copies. Callers may therefore free
 * or mutate the original strings immediately after a successful init().
 *
 * Calling init() again on an initialized policy snapshots the current public
 * fields into new copies before changing anything. Re-init is atomic: if
 * validation or allocation fails (WEFT_ERR_INVALID/WEFT_ERR_CONFLICT/
 * WEFT_ERR_NOMEM), the previous configuration and owned copies remain live
 * and usable. Call weft_loader_policy_free() when done (idempotent); it clears
 * public fields that alias owned copies.
 *
 * List syntax:
 *   - library_paths: ':' separated directory list; surrounding whitespace is
 *     trimmed; empty entries are ignored. $ORIGIN and ${ORIGIN} are expanded
 *     only when a non-NULL, non-empty explicit origin is passed to
 *     weft_loader_find_library(); otherwise such entries are skipped.
 *   - forced_wrapped / forced_emulated / optional_wrapped / optional_emulated:
 *     library names separated by ':', ',' or whitespace. Entries must be
 *     names (no '/'). A versionless entry such as "libfoo.so" or the bare stem
 *     "libfoo" matches libfoo.so and libfoo.so.1; a bare stem matches only that
 *     exact stem before ".so" (so "libfoo" does not match libfoobar.so.1 or
 *     malformed extensions). A versioned entry such as "libfoo.so.1" matches
 *     that exact soname/basename or a longer versioned name on a component
 *     boundary (libfoo.so.1.2), but never libfoo.so.10.
 *
 * Default classification (when no forced/optional list matches):
 *   - system base libraries: wrapped (libc, libm, libpthread, libdl, librt,
 *     libgcc_s, ld-linux-x86-64, libstdc++, libresolv, libutil, libanl,
 *     libcrypt, libnsl, libmvec, libatomic and their .so versions).
 *   - X11/GL/ALSA family (libX11, libXext, libXrender, libXrandr, libXfixes,
 *     libXcursor, libXi, libXinerama, libGL, libGLX, libEGL, libGLESv2,
 *     libGLU, libOpenGL, libasound): default WRAPPED, but configurable via
 *     optional_wrapped/optional_emulated or the forced lists.
 *   - everything else (application x86 libraries): emulated.
 *
 * Precedence: forced_emulated > forced_wrapped > optional_emulated >
 * optional_wrapped > built-in defaults > emulated. Conflicting entries between
 * forced_wrapped and forced_emulated make init() fail with WEFT_ERR_CONFLICT.
 */
typedef struct weft_loader_policy {
    const char *library_paths;
    const char *forced_wrapped;
    const char *forced_emulated;
    /* Extra configurable lists layered over the built-in defaults. */
    const char *optional_wrapped;
    const char *optional_emulated;
    /* If a wrapped library lacks a symbol, allow falling back to emulated. */
    int allow_wrapped_fallback_emulated;

    /* Internal owned copies; do not set or free manually. */
    char *paths_owned;
    char *forced_wrapped_owned;
    char *forced_emulated_owned;
    char *optional_wrapped_owned;
    char *optional_emulated_owned;
    int initialized;
} weft_loader_policy;

/* Validate and normalize a pre-filled policy struct. Returns WEFT_OK,
 * WEFT_ERR_INVALID, WEFT_ERR_CONFLICT or WEFT_ERR_NOMEM. Safe to call again
 * on an initialized policy to replace its configuration. */
int weft_loader_policy_init(weft_loader_policy *policy);

/* Release internal copies. Idempotent; NULL is accepted. */
void weft_loader_policy_free(weft_loader_policy *policy);

/*
 * Classify a library from its soname, basename or full path.
 *
 * Returns WEFT_LOAD_DECISION_WRAPPED / EMULATED on success, or
 * WEFT_LOAD_DECISION_ERROR for invalid arguments/uninitialized policy.
 * If allow_fallback is non-NULL it receives 1 when the result is wrapped and
 * the policy allows emulated fallback for missing wrapped symbols, else 0.
 * If errbuf is non-NULL and errlen > 0 it is always NUL-terminated; it is
 * cleared on success and receives a readable message on error.
 */
weft_load_decision weft_loader_decide(const weft_loader_policy *policy,
                                      const char *library,
                                      int *allow_fallback,
                                      char *errbuf, size_t errlen);

/*
 * Resolve a missing symbol in a wrapped library.
 *
 * Returns WEFT_LOADER_FALLBACK_EMULATED when the library is wrapped and the
 * policy permits emulated fallback, else WEFT_LOADER_FALLBACK_ERROR with a
 * readable message containing the library and symbol names.
 */
weft_loader_fallback weft_loader_symbol_missing(const weft_loader_policy *policy,
                                                const char *library,
                                                const char *symbol,
                                                char *errbuf, size_t errlen);

/*
 * Search only the explicitly configured colon-separated library_paths for
 * soname. Host environment variables and implicit host directories are never
 * consulted. If soname contains '/', it is treated as a direct path.
 * origin (optional) is the directory used to expand $ORIGIN / ${ORIGIN} in
 * both direct-path sonames and library_paths entries; NULL or empty origin is
 * treated as not provided and entries/names containing $ORIGIN are skipped or
 * reported as not found (never expanded to an empty path prefix).
 *
 * Returns WEFT_OK and writes the found absolute/configured path to outbuf, or
 * WEFT_ERR_NOT_FOUND / WEFT_ERR_INVALID / WEFT_ERR_NOMEM. On any error outbuf
 * is set to the empty string when outbuf != NULL and outlen > 0.
 */
int weft_loader_find_library(const char *library_paths,
                             const char *soname,
                             const char *origin,
                             char *outbuf, size_t outlen);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_LOADER_H */
