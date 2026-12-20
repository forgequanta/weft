#ifndef WEFT_LOADER_H
#define WEFT_LOADER_H

/*
 * Weft loader policy module (pure data decisions, no global state).
 *
 * The policy module is the single source of truth for whether a DT_NEEDED /
 * soname library is loaded as a wrapped host native library or as an emulated
 * x86_64 library, and resolves library paths strictly from explicitly
 * configured search directories.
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

/*
 * Policy configuration + internal owned copy of library_paths.
 *
 * Fill library_paths (optional), then call weft_loader_policy_init().
 * On success init() copies library_paths into policy-owned storage and
 * redirects policy->library_paths to that copy. Callers may therefore free or
 * mutate the original string immediately after a successful init().
 *
 * Calling init() again on an initialized policy snapshots the current public
 * library_paths into a new copy before changing anything. Re-init is atomic:
 * if allocation fails (WEFT_ERR_NOMEM), the previous configuration remains
 * live and usable. Call weft_loader_policy_free() when done (idempotent); it
 * clears public fields that alias owned copies.
 *
 * List syntax:
 *   - library_paths: ':' separated directory list; surrounding whitespace is
 *     trimmed; empty entries are ignored. $ORIGIN and ${ORIGIN} are expanded
 *     only when a non-NULL, non-empty explicit origin is passed to
 *     weft_loader_find_library(); otherwise such entries are skipped.
 *
 * Default classification (the only implemented policy):
 *   - wrapped: system base libraries backed by box64 wrapped libraries (libc,
 *     libm, libpthread, libdl, librt, libresolv, libutil, libanl, libcrypt,
 *     libnsl, libmvec, libatomic, libbsd, ld-linux-x86-64) and the
 *     X11/xcb/GL/ALSA/audio/Vulkan host-native family (libX11, libXext,
 *     libXrender, libXrandr, libXfixes, libXcursor, libXi, libXinerama,
 *     libXxf86vm, libXft, libXss, libXpm, libXau, libXdmcp, libX11-xcb,
 *     libXtst, libXt, libXaw, libXcomposite, libXdamage, libXpresent, libXmu,
 *     libSM, libICE, libxkbcommon, libxkbcommon-x11, libxkbfile,
 *     libxkbregistry, libxcb and the libxcb-* extension family, libGL,
 *     libGLX, libGLX_nvidia, libEGL, libGLESv2, libGLU, libOpenGL, libasound,
 *     libpulse, libpulse-simple, libpulse-mainloop-glib, libvulkan,
 *     libtcmalloc_minimal), including their .so version names.
 *   - emulated: everything else, including libstdc++.so.*, libgcc_s.so.*, and
 *     application-bundled x86 libraries.
 *   - A versionless ".so" entry matches "<name>.so" exactly or
 *     "<name>.so.<digits>[.<digits>...]" only; malformed suffixes such as
 *     "libc.so.6.bad"/"libc.so.6x" and non-".so" names such as "libc" are
 *     emulated. The box64 no-hook default uses the same table and rule.
 */
typedef struct weft_loader_policy {
    const char *library_paths;

    /* Internal owned copy; do not set or free manually. */
    char *paths_owned;
    int initialized;
} weft_loader_policy;

/* Validate and normalize a pre-filled policy struct. Returns WEFT_OK,
 * WEFT_ERR_INVALID or WEFT_ERR_NOMEM. Safe to call again on an initialized
 * policy to replace its configuration; on failure old state stays live. */
int weft_loader_policy_init(weft_loader_policy *policy);

/* Release internal copies. Idempotent; NULL is accepted. */
void weft_loader_policy_free(weft_loader_policy *policy);

/*
 * Classify a library from its soname, basename or full path.
 *
 * Returns WEFT_LOAD_DECISION_WRAPPED / EMULATED on success, or
 * WEFT_LOAD_DECISION_ERROR for invalid arguments/uninitialized policy.
 * allow_fallback is retained for source compatibility and is always set to 0
 * (wrapped failures do not silently fall back to emulated loading).
 * If errbuf is non-NULL and errlen > 0 it is always NUL-terminated; it is
 * cleared on success and receives a readable message on error.
 */
weft_load_decision weft_loader_decide(const weft_loader_policy *policy,
                                      const char *library,
                                      int *allow_fallback,
                                      char *errbuf, size_t errlen);

/*
 * Engine library classification callback used through weft_engine_config.
 * user is the owning weft_ctx; path/name describe the library being loaded.
 * Returns WEFT_LOAD_DECISION_WRAPPED/EMULATED or ERROR.
 */
int weft_loader_engine_library_policy(void *user, const char *path,
                                      const char *name);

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

/* Documented default library search collection (task 5.2/5.5) used when
 * library_paths is NULL/empty/whitespace; shared by diagnostics tools. */
const char *weft_loader_default_search_paths(void);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_LOADER_H */
