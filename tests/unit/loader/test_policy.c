#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "loader/weft_loader.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,  \
                    #cond);                                                    \
        }                                                                      \
    } while (0)

#define CHECK_STR_CONTAINS(haystack, needle)                                   \
    do {                                                                       \
        g_checks++;                                                            \
        if ((haystack) == NULL || strstr((haystack), (needle)) == NULL) {      \
            g_failures++;                                                      \
            fprintf(stderr, "%s:%d: expected '%s' to contain '%s' (got: %s)\n",\
                    __FILE__, __LINE__, (haystack) ? (haystack) : "<null>",    \
                    (needle), (haystack) ? (haystack) : "<null>");             \
        }                                                                      \
    } while (0)

static int write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    if (content)
        fputs(content, f);
    return fclose(f) == 0 ? 0 : -1;
}

static int init_default_policy(weft_loader_policy *p)
{
    memset(p, 0, sizeof(*p));
    return weft_loader_policy_init(p);
}

static void test_forced_lists_priority(void)
{
    weft_loader_policy p;
    char err[256];
    int fallback = -1;

    memset(&p, 0, sizeof(p));
    p.forced_wrapped = " libapp.so:libother.so.3 , libspecial.so ";
    p.forced_emulated = "libc.so.6:libm.so";
    p.allow_wrapped_fallback_emulated = 0;
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);

    /* forced_wrapped wins over default application emulated classification */
    err[0] = '\0';
    CHECK(weft_loader_decide(&p, "/opt/app/libapp.so.1", &fallback, err,
                             sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
    CHECK(fallback == 0);
    CHECK(err[0] == '\0');

    CHECK(weft_loader_decide(&p, "libapp.so.7", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "/x/libother.so.3.1", NULL, err,
                             sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "libspecial.so", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

    /* forced_emulated wins over default system wrapped classification */
    CHECK(weft_loader_decide(&p, "libc.so.6", &fallback, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(fallback == 0);
    CHECK(weft_loader_decide(&p, "/lib64/libm.so.6", NULL, err,
                             sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);

    /* version boundary: libother.so.3 does not match libother.so.30 */
    CHECK(weft_loader_decide(&p, "libother.so.30", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);

    /* unlisted application library still defaults to emulated */
    CHECK(weft_loader_decide(&p, "libthirdparty.so.2", NULL, err,
                             sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);

    weft_loader_policy_free(&p);
}

static void test_system_defaults_and_optional_libs(void)
{
    static const char *const wrapped_system[] = {
        "libc.so.6",          "libm.so.6",          "libpthread.so.0",
        "libdl.so.2",         "librt.so.1",         "libgcc_s.so.1",
        "ld-linux-x86-64.so.2", "libstdc++.so.6",   "libresolv.so.2",
        "libutil.so.1",
    };
    static const char *const wrapped_optional_defaults[] = {
        "libX11.so.6", "libGL.so.1", "libEGL.so.1", "libasound.so.2",
    };
    weft_loader_policy p;
    char err[256];
    size_t i;

    CHECK(init_default_policy(&p) == WEFT_OK);

    for (i = 0; i < sizeof(wrapped_system) / sizeof(wrapped_system[0]); i++) {
        err[0] = '\0';
        CHECK(weft_loader_decide(&p, wrapped_system[i], NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
        CHECK(weft_loader_decide(&p, wrapped_system[i], NULL, err,
                                 sizeof(err)) != WEFT_LOAD_DECISION_ERROR);
    }

    /* full path uses basename */
    CHECK(weft_loader_decide(&p, "/usr/lib/x86_64-linux-gnu/libc.so.6", NULL,
                             err, sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);

    /* default application x86 library is emulated */
    CHECK(weft_loader_decide(&p, "/opt/app/libbrowserengine-x86_64.so", NULL,
                             err, sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libfoo.so.1", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libfoo.so.1.2.3", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libcurl.so.4", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);

    /* X11/GL/ALSA default to wrapped and are configurable */
    for (i = 0; i < sizeof(wrapped_optional_defaults) /
                        sizeof(wrapped_optional_defaults[0]);
         i++) {
        CHECK(weft_loader_decide(&p, wrapped_optional_defaults[i], NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
    }

    weft_loader_policy_free(&p);

    /* optional_emulated overrides default wrapped X11/GL/ALSA choices */
    memset(&p, 0, sizeof(p));
    p.optional_emulated = "libGL.so, libasound.so.2";
    p.optional_wrapped = "libcustom.so";
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(weft_loader_decide(&p, "libGL.so.1", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libasound.so.2", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libX11.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "libcustom.so.4", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    weft_loader_policy_free(&p);

    /* forced_emulated can also override X11/GL/ALSA */
    memset(&p, 0, sizeof(p));
    p.forced_emulated = "libX11.so.6";
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(weft_loader_decide(&p, "libX11.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "/usr/lib/libX11.so.6", NULL, err,
                             sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);
    weft_loader_policy_free(&p);
}

static void test_wrapped_symbol_fallback(void)
{
    weft_loader_policy p;
    char err[256];
    int fallback = -1;

    /* fallback disabled: explicit readable error */
    memset(&p, 0, sizeof(p));
    p.allow_wrapped_fallback_emulated = 0;
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(weft_loader_decide(&p, "libc.so.6", &fallback, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(fallback == 0);
    err[0] = '\0';
    CHECK(weft_loader_symbol_missing(&p, "libc.so.6", "weft_missing_symbol",
                                     err, sizeof(err)) ==
          WEFT_LOADER_FALLBACK_ERROR);
    CHECK_STR_CONTAINS(err, "weft_missing_symbol");
    CHECK_STR_CONTAINS(err, "libc.so.6");
    weft_loader_policy_free(&p);

    /* fallback enabled: signal emulated fallback is allowed */
    memset(&p, 0, sizeof(p));
    p.allow_wrapped_fallback_emulated = 1;
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    err[0] = '\0';
    CHECK(weft_loader_decide(&p, "libc.so.6", &fallback, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(fallback == 1);
    err[0] = '\0';
    CHECK(weft_loader_symbol_missing(&p, "libc.so.6", "weft_missing_symbol",
                                     err, sizeof(err)) ==
          WEFT_LOADER_FALLBACK_EMULATED);
    /* emulated library has no wrapped symbol table to miss */
    CHECK(weft_loader_symbol_missing(&p, "libapp.so.1", "some_symbol", err,
                                     sizeof(err)) ==
          WEFT_LOADER_FALLBACK_ERROR);
    CHECK_STR_CONTAINS(err, "libapp.so.1");
    weft_loader_policy_free(&p);
}

static void test_invalid_inputs_and_errors(void)
{
    weft_loader_policy p;
    char err[256];
    int fallback = 1;

    /* NULL policy */
    CHECK(weft_loader_policy_init(NULL) == WEFT_ERR_INVALID);
    err[0] = '\0';
    fallback = 1;
    CHECK(weft_loader_decide(NULL, "libc.so.6", &fallback, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_ERROR);
    CHECK(fallback == 0);
    CHECK(err[0] != '\0');
    CHECK(weft_loader_symbol_missing(NULL, "libc.so.6", "foo", err,
                                     sizeof(err)) ==
          WEFT_LOADER_FALLBACK_ERROR);
    CHECK(err[0] != '\0');

    CHECK(init_default_policy(&p) == WEFT_OK);

    /* NULL / empty / whitespace-only / directory-only library names */
    err[0] = '\0';
    fallback = 1;
    CHECK(weft_loader_decide(&p, NULL, &fallback, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_ERROR);
    CHECK(fallback == 0);
    CHECK(err[0] != '\0');

    err[0] = '\0';
    fallback = 1;
    CHECK(weft_loader_decide(&p, "", &fallback, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_ERROR);
    CHECK(fallback == 0);
    CHECK(err[0] != '\0');

    err[0] = '\0';
    CHECK(weft_loader_decide(&p, "   \t\n ", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_ERROR);
    CHECK(err[0] != '\0');

    err[0] = '\0';
    CHECK(weft_loader_decide(&p, "/opt/app/", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_ERROR);
    CHECK(err[0] != '\0');

    /* NULL error buffer and zero length must not crash */
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, NULL, 0) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, NULL, NULL, NULL, 0) ==
          WEFT_LOAD_DECISION_ERROR);
    err[0] = 'x';
    CHECK(weft_loader_decide(&p, NULL, NULL, err, 0) ==
          WEFT_LOAD_DECISION_ERROR);
    CHECK(err[0] == 'x');

    /* tiny error buffer is still NUL terminated and truncated */
    memset(err, 'Z', sizeof(err));
    CHECK(weft_loader_decide(&p, NULL, NULL, err, 8) ==
          WEFT_LOAD_DECISION_ERROR);
    CHECK(strlen(err) < 8);
    CHECK(err[0] != '\0');

    /* symbol_missing invalid args */
    err[0] = '\0';
    CHECK(weft_loader_symbol_missing(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOADER_FALLBACK_ERROR);
    CHECK(err[0] != '\0');

    weft_loader_policy_free(&p);

    /* Uninitialized policy is rejected safely */
    memset(&p, 0, sizeof(p));
    err[0] = '\0';
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_ERROR);
    CHECK(err[0] != '\0');

    /* Conflicting forced entries are invalid configuration */
    memset(&p, 0, sizeof(p));
    p.forced_wrapped = "libfoo.so";
    p.forced_emulated = "libfoo.so.1";
    CHECK(weft_loader_policy_init(&p) == WEFT_ERR_CONFLICT);
    weft_loader_policy_free(&p);

    /* Paths are not valid library names in forced lists */
    memset(&p, 0, sizeof(p));
    p.forced_wrapped = "/usr/lib/libfoo.so";
    CHECK(weft_loader_policy_init(&p) == WEFT_ERR_INVALID);
    weft_loader_policy_free(&p);

    /* free is idempotent */
    CHECK(init_default_policy(&p) == WEFT_OK);
    weft_loader_policy_free(&p);
    weft_loader_policy_free(&p);
}

static void test_explicit_search_paths_only(void)
{
    char tmpl[] = "/tmp/weft_loader_policy_XXXXXX";
    char *dir = mkdtemp(tmpl);
    char lib_path[512];
    char other_dir[512];
    char out[512];
    char env_snapshot_ld[512];
    char env_snapshot_preload[512];
    char env_snapshot_box64[512];
    const char *old_ld;
    const char *old_preload;
    const char *old_box64;
    int had_ld, had_preload, had_box64;
    weft_loader_policy p;

    CHECK(dir != NULL);
    if (!dir)
        return;

    snprintf(lib_path, sizeof(lib_path), "%s/libonly.so.1", dir);
    snprintf(other_dir, sizeof(other_dir), "%s/empty", dir);
    CHECK(write_file(lib_path, "not an elf") == 0);
    CHECK(mkdir(other_dir, 0700) == 0);

    /* Save and install hostile host environment variables. */
    old_ld = getenv("LD_LIBRARY_PATH");
    had_ld = old_ld != NULL;
    if (had_ld)
        snprintf(env_snapshot_ld, sizeof(env_snapshot_ld), "%s", old_ld);
    old_preload = getenv("LD_PRELOAD");
    had_preload = old_preload != NULL;
    if (had_preload)
        snprintf(env_snapshot_preload, sizeof(env_snapshot_preload), "%s",
                 old_preload);
    old_box64 = getenv("BOX64_LD_LIBRARY_PATH");
    had_box64 = old_box64 != NULL;
    if (had_box64)
        snprintf(env_snapshot_box64, sizeof(env_snapshot_box64), "%s",
                 old_box64);

    setenv("LD_LIBRARY_PATH", dir, 1);
    setenv("LD_PRELOAD", "/nonexistent/libevil.so", 1);
    setenv("BOX64_LD_LIBRARY_PATH", dir, 1);

    /* NULL/empty configured paths must NOT consult host environment. */
    out[0] = '\0';
    CHECK(weft_loader_find_library(NULL, "libonly.so.1", NULL, out,
                                   sizeof(out)) == WEFT_ERR_NOT_FOUND);
    CHECK(out[0] == '\0');
    CHECK(weft_loader_find_library("", "libonly.so.1", NULL, out,
                                   sizeof(out)) == WEFT_ERR_NOT_FOUND);

    /* Unrelated explicit path does not fall back to LD_LIBRARY_PATH. */
    CHECK(weft_loader_find_library(other_dir, "libonly.so.1", NULL, out,
                                   sizeof(out)) == WEFT_ERR_NOT_FOUND);

    /* Explicit path finds the library. */
    out[0] = '\0';
    CHECK(weft_loader_find_library(dir, "libonly.so.1", NULL, out,
                                   sizeof(out)) == WEFT_OK);
    CHECK(strcmp(out, lib_path) == 0);

    /* Colon separated paths with whitespace trimming and missing dirs. */
    {
        char paths[1024];
        snprintf(paths, sizeof(paths), "  /definitely/missing : %s :  %s ",
                 other_dir, dir);
        out[0] = '\0';
        CHECK(weft_loader_find_library(paths, "libonly.so.1", NULL, out,
                                       sizeof(out)) == WEFT_OK);
        CHECK(strcmp(out, lib_path) == 0);
    }

    /* Direct path containing '/' is accepted if it exists. */
    out[0] = '\0';
    CHECK(weft_loader_find_library(NULL, lib_path, NULL, out, sizeof(out)) ==
          WEFT_OK);
    CHECK(strcmp(out, lib_path) == 0);
    CHECK(weft_loader_find_library(NULL, "/nonexistent/libnope.so",
                                   NULL, out, sizeof(out)) ==
          WEFT_ERR_NOT_FOUND);

    /* $ORIGIN expansion for explicit paths and direct-path sonames. */
    {
        char origin_lib[512];
        char origin_soname[512];
        char origin_paths[1024];
        snprintf(origin_lib, sizeof(origin_lib), "%s/liborigin.so", dir);
        CHECK(write_file(origin_lib, "x") == 0);
        snprintf(origin_paths, sizeof(origin_paths),
                 "$ORIGIN:/nonexistent:${ORIGIN}/empty");
        out[0] = '\0';
        CHECK(weft_loader_find_library(origin_paths, "liborigin.so", dir, out,
                                       sizeof(out)) == WEFT_OK);
        CHECK(strcmp(out, origin_lib) == 0);
        /* ${ORIGIN} in an explicit path with a trailing slash entry. */
        out[0] = '\0';
        CHECK(weft_loader_find_library("${ORIGIN}", "liborigin.so", dir, out,
                                       sizeof(out)) == WEFT_OK);
        CHECK(strcmp(out, origin_lib) == 0);

        /* Direct-path soname forms with $ORIGIN and ${ORIGIN}. */
        snprintf(origin_soname, sizeof(origin_soname), "$ORIGIN/liborigin.so");
        out[0] = '\0';
        CHECK(weft_loader_find_library(NULL, origin_soname, dir, out,
                                       sizeof(out)) == WEFT_OK);
        CHECK(strcmp(out, origin_lib) == 0);

        snprintf(origin_soname, sizeof(origin_soname),
                 "${ORIGIN}/liborigin.so");
        out[0] = '\0';
        CHECK(weft_loader_find_library(NULL, origin_soname, dir, out,
                                       sizeof(out)) == WEFT_OK);
        CHECK(strcmp(out, origin_lib) == 0);

        snprintf(origin_soname, sizeof(origin_soname),
                 "$ORIGIN/empty/../liborigin.so");
        out[0] = '\0';
        CHECK(weft_loader_find_library(NULL, origin_soname, dir, out,
                                       sizeof(out)) == WEFT_OK);
        CHECK(strstr(out, "/liborigin.so") != NULL);

        /* Empty origin is treated as not provided for direct paths. */
        snprintf(origin_soname, sizeof(origin_soname), "$ORIGIN/liborigin.so");
        CHECK(weft_loader_find_library(NULL, origin_soname, NULL, out,
                                       sizeof(out)) == WEFT_ERR_NOT_FOUND);
        CHECK(weft_loader_find_library(NULL, origin_soname, "", out,
                                       sizeof(out)) == WEFT_ERR_NOT_FOUND);
        snprintf(origin_soname, sizeof(origin_soname),
                 "${ORIGIN}/liborigin.so");
        CHECK(weft_loader_find_library(NULL, origin_soname, "", out,
                                       sizeof(out)) == WEFT_ERR_NOT_FOUND);

        /* Without an origin, $ORIGIN path entries are not silently searched
         * (NULL and empty origin alike); same for explicit library_paths. */
        CHECK(weft_loader_find_library("$ORIGIN", "liborigin.so", NULL, out,
                                       sizeof(out)) == WEFT_ERR_NOT_FOUND);
        CHECK(weft_loader_find_library("$ORIGIN", "liborigin.so", "", out,
                                       sizeof(out)) == WEFT_ERR_NOT_FOUND);
        CHECK(weft_loader_find_library("${ORIGIN}", "liborigin.so", "", out,
                                       sizeof(out)) == WEFT_ERR_NOT_FOUND);
        unlink(origin_lib);
    }

    /* Buffer too small yields error and NUL-terminated output. */
    memset(out, 'Q', sizeof(out));
    CHECK(weft_loader_find_library(dir, "libonly.so.1", NULL, out, 4) ==
          WEFT_ERR_NOMEM);
    CHECK(out[3] == '\0' || out[0] == '\0');
    CHECK(weft_loader_find_library(dir, NULL, NULL, out, sizeof(out)) ==
          WEFT_ERR_INVALID);
    CHECK(weft_loader_find_library(dir, "libonly.so.1", NULL, NULL, 0) ==
          WEFT_ERR_INVALID);

    /* Policy normalizes library_paths itself, and decision never touches env. */
    memset(&p, 0, sizeof(p));
    p.library_paths = " /tmp/a : /tmp/b ";
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, NULL, 0) ==
          WEFT_LOAD_DECISION_WRAPPED);
    weft_loader_policy_free(&p);

    /* Host environment must be unchanged by the policy module. */
    CHECK(strcmp(getenv("LD_LIBRARY_PATH"), dir) == 0);
    CHECK(strcmp(getenv("LD_PRELOAD"), "/nonexistent/libevil.so") == 0);
    CHECK(strcmp(getenv("BOX64_LD_LIBRARY_PATH"), dir) == 0);

    /* Restore environment. */
    if (had_ld)
        setenv("LD_LIBRARY_PATH", env_snapshot_ld, 1);
    else
        unsetenv("LD_LIBRARY_PATH");
    if (had_preload)
        setenv("LD_PRELOAD", env_snapshot_preload, 1);
    else
        unsetenv("LD_PRELOAD");
    if (had_box64)
        setenv("BOX64_LD_LIBRARY_PATH", env_snapshot_box64, 1);
    else
        unsetenv("BOX64_LD_LIBRARY_PATH");

    unlink(lib_path);
    rmdir(other_dir);
    rmdir(dir);
}

static void test_odd_names_and_independence(void)
{
    weft_loader_policy p;
    char err[256];

    CHECK(init_default_policy(&p) == WEFT_OK);

    /* Unknown extension / odd version suffixes still classify deterministically */
    CHECK(weft_loader_decide(&p, "libfoo.dylib", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libfoo.so.", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libfoo.so.1.2.3", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    /* "libc.sox" must not match system libc */
    CHECK(weft_loader_decide(&p, "libc.sox.1", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    /* trailing whitespace around input is tolerated */
    CHECK(weft_loader_decide(&p, "  libc.so.6  ", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

    /* Bare stem token "libfoo" matches libfoo.so[.version] exactly, not
     * longer stems such as libfoobar or malformed extensions. */
    {
        weft_loader_policy stem;
        memset(&stem, 0, sizeof(stem));
        stem.forced_wrapped = "libfoo";
        CHECK(weft_loader_policy_init(&stem) == WEFT_OK);
        CHECK(weft_loader_decide(&stem, "libfoo.so", NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
        CHECK(weft_loader_decide(&stem, "libfoo.so.1", NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
        CHECK(weft_loader_decide(&stem, "/opt/x/libfoo.so.2.3", NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
        CHECK(weft_loader_decide(&stem, "libfoobar.so.1", NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);
        CHECK(weft_loader_decide(&stem, "libfoo.sox.1", NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);
        CHECK(weft_loader_decide(&stem, "libfoo", NULL, err, sizeof(err)) ==
              WEFT_LOAD_DECISION_WRAPPED);
        weft_loader_policy_free(&stem);
    }

    /* Two policies are independent. */
    {
        weft_loader_policy p2;
        memset(&p2, 0, sizeof(p2));
        p2.forced_emulated = "libc.so.6";
        CHECK(weft_loader_policy_init(&p2) == WEFT_OK);
        CHECK(weft_loader_decide(&p2, "libc.so.6", NULL, err, sizeof(err)) ==
              WEFT_LOAD_DECISION_EMULATED);
        CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
              WEFT_LOAD_DECISION_WRAPPED);
        weft_loader_policy_free(&p2);
    }

    weft_loader_policy_free(&p);
}

static void test_reinit_owned_and_failure_rollback(void)
{
    weft_loader_policy p;
    char err[256];
    char *orig_paths = strdup(" /tmp/first : /tmp/second ");
    char *orig_emulated = strdup("libc.so.6");
    char *orig_optional = strdup("libopt.so");

    CHECK(orig_paths != NULL && orig_emulated != NULL && orig_optional != NULL);
    if (!orig_paths || !orig_emulated || !orig_optional) {
        free(orig_paths);
        free(orig_emulated);
        free(orig_optional);
        return;
    }

    memset(&p, 0, sizeof(p));
    p.library_paths = orig_paths;
    p.forced_emulated = orig_emulated;
    p.optional_wrapped = orig_optional;
    p.allow_wrapped_fallback_emulated = 1;
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    /* Public fields now refer to policy-owned copies. */
    CHECK(p.library_paths != orig_paths);
    CHECK(p.forced_emulated != orig_emulated);
    CHECK(p.optional_wrapped != orig_optional);
    CHECK(strcmp(p.library_paths, " /tmp/first : /tmp/second ") == 0);
    CHECK(strcmp(p.forced_emulated, "libc.so.6") == 0);
    CHECK(strcmp(p.optional_wrapped, "libopt.so") == 0);
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libopt.so.2", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

    /* Caller releases original strings immediately after init. */
    free(orig_paths);
    free(orig_emulated);
    free(orig_optional);
    orig_paths = orig_emulated = orig_optional = NULL;

    /* Re-init without touching public fields must not touch freed originals. */
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(strcmp(p.library_paths, " /tmp/first : /tmp/second ") == 0);
    CHECK(strcmp(p.forced_emulated, "libc.so.6") == 0);
    CHECK(strcmp(p.optional_wrapped, "libopt.so") == 0);
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libopt.so.2", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

    /* Failed re-init (conflict) keeps the old configuration live and valid. */
    p.forced_wrapped = "libc.so.6";
    CHECK(weft_loader_policy_init(&p) == WEFT_ERR_CONFLICT);
    CHECK(strcmp(p.library_paths, " /tmp/first : /tmp/second ") == 0);
    CHECK(strcmp(p.forced_emulated, "libc.so.6") == 0);
    CHECK(strcmp(p.optional_wrapped, "libopt.so") == 0);
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libopt.so.2", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

    /* Failed re-init (invalid forced path) also keeps old state untouched. */
    p.forced_wrapped = "/bad/path/libfoo.so";
    CHECK(weft_loader_policy_init(&p) == WEFT_ERR_INVALID);
    CHECK(strcmp(p.forced_emulated, "libc.so.6") == 0);
    CHECK(weft_loader_decide(&p, "libopt.so.2", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

    /* Successful re-init after replacing public fields swaps owned copies. */
    p.forced_wrapped = NULL;
    p.library_paths = "/tmp/new : /tmp/newer";
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(strcmp(p.library_paths, "/tmp/new : /tmp/newer") == 0);
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);

    /* Clearing a public field and re-initing removes that option. */
    p.optional_wrapped = NULL;
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(weft_loader_decide(&p, "libopt.so.2", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);

    weft_loader_policy_free(&p);
    /* Public fields that aliased owned copies are cleared by free(). */
    CHECK(p.library_paths == NULL);
    CHECK(p.forced_emulated == NULL);
    CHECK(p.optional_wrapped == NULL);
}

static void test_duplicate_entries_and_reinit(void)
{
    weft_loader_policy p;
    char err[256];

    /* Duplicate non-conflicting entries are harmless. */
    memset(&p, 0, sizeof(p));
    p.forced_wrapped = "libfoo.so:libfoo.so.1:libfoo.so";
    p.forced_emulated = "libbar.so:libbar.so";
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(weft_loader_decide(&p, "libfoo.so.1", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "libbar.so.2", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);

    /* Reinitializing an already initialized policy is supported. */
    p.forced_wrapped = NULL;
    p.forced_emulated = NULL;
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(weft_loader_decide(&p, "libfoo.so.1", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    weft_loader_policy_free(&p);
}

int main(void)
{
    test_forced_lists_priority();
    test_system_defaults_and_optional_libs();
    test_wrapped_symbol_fallback();
    test_invalid_inputs_and_errors();
    test_explicit_search_paths_only();
    test_odd_names_and_independence();
    test_duplicate_entries_and_reinit();
    test_reinit_owned_and_failure_rollback();

    if (g_failures) {
        fprintf(stderr, "loader_policy: %d/%d checks FAILED\n", g_failures,
                g_checks);
        return 1;
    }
    printf("loader_policy: all %d checks passed\n", g_checks);
    return 0;
}
