/* SPDX-License-Identifier: MIT
 *
 * Single source of truth for Weft's built-in wrapped library classification
 * table and default guest library search path set. The root loader policy
 * (src/loader/policy.c), tools/weft-check-deps.c, and the embedded box64
 * engine default policy (third_party/box64/src/box64context.c) include this
 * root header instead of maintaining manually synchronized copies. Keeping
 * it in the root include directory also works for prebuilt-engine builds
 * without requiring the box64 source tree.
 */
#ifndef WEFT_DEFAULT_POLICY_TABLE_H
#define WEFT_DEFAULT_POLICY_TABLE_H

/*
 * Built-in wrapped libraries: base runtimes with a box64 wrapped backend and
 * the X11/xcb/GL/ALSA/audio/Vulkan host-native family. libstdc++ and libgcc_s
 * have no wrapped backend and are intentionally classified as emulated.
 *
 * libxcb-render and libxcb-render-util are intentionally emulated because
 * their box64 wrapped tables are incomplete (for example libcairo requires
 * xcb_render_* symbols absent from the wrapped libxcb-render export set).
 *
 * Matching is by basename with the strict ".so(\.digits)*" rule; both
 * consumers implement the same token matcher.
 */
#define WEFT_DEFAULT_WRAPPED_LIB_TOKENS                                      \
    "libc.so",          "libm.so",          "libpthread.so",                 \
    "libdl.so",         "librt.so",         "ld-linux-x86-64.so",            \
    "libresolv.so",     "libutil.so",       "libanl.so",                     \
    "libcrypt.so",      "libnsl.so",        "libmvec.so",                    \
    "libatomic.so",     "libbsd.so",                                         \
    "libX11.so",        "libXext.so",       "libXrender.so",                 \
    "libXrandr.so",     "libXfixes.so",     "libXcursor.so",                 \
    "libXi.so",         "libXinerama.so",   "libXxf86vm.so",                 \
    "libXft.so",        "libXss.so",        "libXpm.so",                     \
    "libXau.so",        "libXdmcp.so",      "libX11-xcb.so",                 \
    "libXtst.so",       "libXt.so",         "libXaw.so",                     \
    "libXcomposite.so", "libXdamage.so",    "libXpresent.so",                \
    "libXmu.so",        "libSM.so",         "libICE.so",                     \
    "libxkbcommon.so",  "libxkbcommon-x11.so",                               \
    "libxkbfile.so",    "libxkbregistry.so",                                 \
    "libxcb.so",        "libxcb-cursor.so", "libxcb-xfixes.so",              \
    "libxcb-shape.so",  "libxcb-shm.so",    "libxcb-randr.so",               \
    "libxcb-present.so", "libxcb-image.so", "libxcb-keysyms.so",             \
    "libxcb-xtest.so",  "libxcb-glx.so",    "libxcb-dri2.so",                \
    "libxcb-dri3.so",   "libxcb-icccm.so",  "libxcb-util.so",                \
    "libxcb-res.so",                                                         \
    "libxcb-sync.so",   "libxcb-xinerama.so", "libxcb-xinput.so",            \
    "libxcb-xkb.so",                                                         \
    "libGL.so",         "libGLX.so",        "libGLX_nvidia.so",              \
    "libEGL.so",        "libGLESv2.so",     "libGLU.so",                     \
    "libOpenGL.so",     "libasound.so",     "libpulse.so",                   \
    "libpulse-simple.so", "libpulse-mainloop-glib.so",                       \
    "libvulkan.so",     "libtcmalloc_minimal.so"

/*
 * Documented default guest library search set (only used when library_paths
 * is unset, empty or whitespace-only). Host LD_LIBRARY_PATH/LD_PRELOAD and
 * BOX64_LD_LIBRARY_PATH must never be appended to or consulted for this set.
 *
 * The set is split into relative names that are always searched and absolute
 * host directories that are only added when they exist:
 *   - WEFT_DEFAULT_LIBRARY_RELATIVE_PATHS: colon-separated relative entries.
 *   - WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIR_LIST: comma-separated array elements
 *     (no trailing comma; append NULL when building a NULL-terminated array).
 *   - WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIRS(X): X-macro invoking X(dir) for each
 *     absolute directory.
 *   - WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIR_COUNT: number of absolute dirs.
 *   - WEFT_DEFAULT_LIBRARY_SEARCH_PATHS: full colon-separated aggregate for
 *     callers that do not apply the FileExist() filter (compat/oracle).
 */
#define WEFT_DEFAULT_LIBRARY_RELATIVE_PATHS ".:lib:lib64:x86_64:bin64:libs64"

#define WEFT_DEFAULT_LIBRARY_DIR_LIBC "/lib/x86_64-linux-gnu"
#define WEFT_DEFAULT_LIBRARY_DIR_USR_LIBC "/usr/lib/x86_64-linux-gnu"
#define WEFT_DEFAULT_LIBRARY_DIR_USR_X86_64 "/usr/x86_64-linux-gnu/lib"
#define WEFT_DEFAULT_LIBRARY_DIR_BOX64 "/usr/lib/box64-x86_64-linux-gnu"
#define WEFT_DEFAULT_LIBRARY_DIR_OPT_BOX64 "/opt/box64/lib64"
#define WEFT_DEFAULT_LIBRARY_DIR_GNEMUL_LIB \
    "/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu"
#define WEFT_DEFAULT_LIBRARY_DIR_GNEMUL_USR \
    "/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu"

#define WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIR_LIST                               \
    WEFT_DEFAULT_LIBRARY_DIR_LIBC,                                           \
    WEFT_DEFAULT_LIBRARY_DIR_USR_LIBC,                                       \
    WEFT_DEFAULT_LIBRARY_DIR_USR_X86_64,                                     \
    WEFT_DEFAULT_LIBRARY_DIR_BOX64,                                          \
    WEFT_DEFAULT_LIBRARY_DIR_OPT_BOX64,                                      \
    WEFT_DEFAULT_LIBRARY_DIR_GNEMUL_LIB,                                     \
    WEFT_DEFAULT_LIBRARY_DIR_GNEMUL_USR

#define WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIRS(X)                                \
    X(WEFT_DEFAULT_LIBRARY_DIR_LIBC)                                         \
    X(WEFT_DEFAULT_LIBRARY_DIR_USR_LIBC)                                     \
    X(WEFT_DEFAULT_LIBRARY_DIR_USR_X86_64)                                   \
    X(WEFT_DEFAULT_LIBRARY_DIR_BOX64)                                        \
    X(WEFT_DEFAULT_LIBRARY_DIR_OPT_BOX64)                                    \
    X(WEFT_DEFAULT_LIBRARY_DIR_GNEMUL_LIB)                                   \
    X(WEFT_DEFAULT_LIBRARY_DIR_GNEMUL_USR)

#define WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIR_COUNT 7

#define WEFT_DEFAULT_LIBRARY_SEARCH_PATHS                                    \
    WEFT_DEFAULT_LIBRARY_RELATIVE_PATHS ":"                                  \
    WEFT_DEFAULT_LIBRARY_DIR_LIBC ":"                                        \
    WEFT_DEFAULT_LIBRARY_DIR_USR_LIBC ":"                                    \
    WEFT_DEFAULT_LIBRARY_DIR_USR_X86_64 ":"                                  \
    WEFT_DEFAULT_LIBRARY_DIR_BOX64 ":"                                       \
    WEFT_DEFAULT_LIBRARY_DIR_OPT_BOX64 ":"                                   \
    WEFT_DEFAULT_LIBRARY_DIR_GNEMUL_LIB ":"                                  \
    WEFT_DEFAULT_LIBRARY_DIR_GNEMUL_USR

#endif /* WEFT_DEFAULT_POLICY_TABLE_H */
