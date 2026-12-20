#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "loader/weft_loader.h"
#include "weft_default_policy_table.h"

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

static void test_system_default_classification(void)
{
    static const char *const wrapped[] = {
        "libc.so.6",          "libm.so.6",          "libpthread.so.0",
        "libdl.so.2",         "librt.so.1",         "ld-linux-x86-64.so.2",
        "libresolv.so.2",     "libutil.so.1",       "libanl.so.1",
        "libcrypt.so.1",      "libnsl.so.1",        "libmvec.so.1",
        "libatomic.so.1",     "libbsd.so.0",        "libX11.so.6",
        "libXext.so.6",       "libX11-xcb.so.1",    "libXtst.so.6",
        "libXt.so.6",         "libXcomposite.so.1", "libXdamage.so.1",
        "libXmu.so.6",        "libSM.so.6",         "libICE.so.6",
        "libxcb-shape.so.0",  "libxcb-randr.so.0",  "libpulse-mainloop-glib.so.0",
        "libGL.so.1",         "libGLX.so.0",        "libEGL.so.1",
        "libGLESv2.so.2",     "libasound.so.2",
    };
    static const char *const emulated[] = {
        "libstdc++.so.6",     "libgcc_s.so.1",      "libfoo.so.1",
        "libcurl.so.4",       "libffi.so.6",        "libssl.so.3",
        "/opt/app/libbrowserengine-x86_64.so",
        "/usr/lib/x86_64-linux-gnu/libstdc++.so.6",
    };
    weft_loader_policy p;
    char err[256];
    size_t i;

    CHECK(init_default_policy(&p) == WEFT_OK);
    for (i = 0; i < sizeof(wrapped) / sizeof(wrapped[0]); i++) {
        int fallback = -1;
        err[0] = '\0';
        CHECK(weft_loader_decide(&p, wrapped[i], &fallback, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
        CHECK(fallback == 0);
        CHECK(err[0] == '\0');
    }
    for (i = 0; i < sizeof(emulated) / sizeof(emulated[0]); i++) {
        err[0] = '\0';
        CHECK(weft_loader_decide(&p, emulated[i], NULL, err, sizeof(err)) ==
              WEFT_LOAD_DECISION_EMULATED);
    }
    /* Explicit absolute paths do not bypass policy classification. */
    CHECK(weft_loader_decide(&p, "/tmp/fake/libcrypt.so.1", NULL, err,
                             sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "/tmp/fake/libstdc++.so.6", NULL, err,
                             sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);
    /* full path uses basename */
    CHECK(weft_loader_decide(&p, "/usr/lib/x86_64-linux-gnu/libc.so.6", NULL,
                             err, sizeof(err)) == WEFT_LOAD_DECISION_WRAPPED);
    weft_loader_policy_free(&p);
}

static void test_token_boundaries(void)
{
    weft_loader_policy p;
    char err[256];

    CHECK(init_default_policy(&p) == WEFT_OK);

    /* Versionless tokens match .so and .so.<digits>; not similar stems. */
    CHECK(weft_loader_decide(&p, "libc.so", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "libc.so.6.0.1", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "libc.sox.1", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libcrypt.so.1", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "libGL.so.1", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "libGLX.so.0", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "libGLESv2.so.2", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);
    CHECK(weft_loader_decide(&p, "libfoo.dylib", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libfoo.so.", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libc.so.6.bad", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libc.so.6x", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libc", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);
    CHECK(weft_loader_decide(&p, "libxcb-shape.so.0.bad", NULL, err,
                             sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);
    /* trailing whitespace around input is tolerated */
    CHECK(weft_loader_decide(&p, "  libc.so.6  ", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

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

    weft_loader_policy_free(&p);

    /* Uninitialized policy is rejected safely */
    memset(&p, 0, sizeof(p));
    err[0] = '\0';
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_ERROR);
    CHECK(err[0] != '\0');

    /* free is idempotent */
    CHECK(init_default_policy(&p) == WEFT_OK);
    weft_loader_policy_free(&p);
    weft_loader_policy_free(&p);
}

static void test_policy_lifecycle_paths(void)
{
    weft_loader_policy p;
    char *orig_paths = strdup(" /tmp/first : /tmp/second ");
    char err[256];

    CHECK(orig_paths != NULL);
    if (!orig_paths)
        return;

    memset(&p, 0, sizeof(p));
    p.library_paths = orig_paths;
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    /* Public field now refers to a policy-owned copy. */
    CHECK(p.library_paths != orig_paths);
    CHECK(strcmp(p.library_paths, " /tmp/first : /tmp/second ") == 0);
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

    /* Caller releases original string immediately after init. */
    free(orig_paths);
    orig_paths = NULL;

    /* Re-init without touching public field must not touch freed original. */
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(strcmp(p.library_paths, " /tmp/first : /tmp/second ") == 0);
    CHECK(weft_loader_decide(&p, "libstdc++.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_EMULATED);

    /* Re-init after replacing public field swaps owned copies. */
    p.library_paths = "/tmp/new : /tmp/newer";
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(strcmp(p.library_paths, "/tmp/new : /tmp/newer") == 0);
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

    /* Clearing library_paths and re-initing removes the owned copy. */
    p.library_paths = NULL;
    CHECK(weft_loader_policy_init(&p) == WEFT_OK);
    CHECK(p.library_paths == NULL);
    CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
          WEFT_LOAD_DECISION_WRAPPED);

    weft_loader_policy_free(&p);
    CHECK(p.library_paths == NULL);
    CHECK(p.paths_owned == NULL);
    CHECK(p.initialized == 0);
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

    /* Exact version token selection: libfoo.so.1.bad must never satisfy a
     * request for libfoo.so.1, and a malformed-only directory has no match. */
    {
        char versioned[512];
        char bad[512];
        snprintf(versioned, sizeof(versioned), "%s/libfoo.so.1", dir);
        snprintf(bad, sizeof(bad), "%s/libfoo.so.1.bad", dir);
        CHECK(write_file(bad, "x") == 0);
        out[0] = '\0';
        CHECK(weft_loader_find_library(dir, "libfoo.so.1", NULL, out,
                                       sizeof(out)) == WEFT_ERR_NOT_FOUND);
        CHECK(write_file(versioned, "x") == 0);
        out[0] = '\0';
        CHECK(weft_loader_find_library(dir, "libfoo.so.1", NULL, out,
                                       sizeof(out)) == WEFT_OK);
        CHECK(strcmp(out, versioned) == 0);
        unlink(versioned);
        unlink(bad);
    }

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

static void test_default_search_paths_contract(void)
{
    const char *paths = weft_loader_default_search_paths();
    static const char *const abs_dirs[] = {
        WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIR_LIST,
        NULL,
    };
    size_t i;

    CHECK(paths != NULL);
    if (paths == NULL)
        return;
    /* Documented default set, kept in the shared policy table header. */
    CHECK(strcmp(paths,
                 ".:lib:lib64:x86_64:bin64:libs64"
                 ":/lib/x86_64-linux-gnu"
                 ":/usr/lib/x86_64-linux-gnu"
                 ":/usr/x86_64-linux-gnu/lib"
                 ":/usr/lib/box64-x86_64-linux-gnu"
                 ":/opt/box64/lib64"
                 ":/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu"
                 ":/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu") == 0);
    /* Split shared-header view: relative entries plus absolute dirs list. */
    CHECK(strcmp(paths, WEFT_DEFAULT_LIBRARY_SEARCH_PATHS) == 0);
    CHECK(strcmp(WEFT_DEFAULT_LIBRARY_SEARCH_PATHS,
                 WEFT_DEFAULT_LIBRARY_RELATIVE_PATHS
                 ":/lib/x86_64-linux-gnu"
                 ":/usr/lib/x86_64-linux-gnu"
                 ":/usr/x86_64-linux-gnu/lib"
                 ":/usr/lib/box64-x86_64-linux-gnu"
                 ":/opt/box64/lib64"
                 ":/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu"
                 ":/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu") == 0);
    CHECK(sizeof(abs_dirs) / sizeof(abs_dirs[0]) - 1 ==
          WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIR_COUNT);
    CHECK(WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIR_COUNT == 7);
    for (i = 0; abs_dirs[i] != NULL; i++) {
        CHECK(abs_dirs[i][0] == '/');
        CHECK(strstr(paths, abs_dirs[i]) != NULL);
    }
    {
        size_t xcount = 0;
#define WEFT_TEST_COUNT_DIR(dir)                                             \
    do {                                                                     \
        xcount++;                                                            \
        CHECK(strstr(paths, (dir)) != NULL);                                 \
    } while (0);
        WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIRS(WEFT_TEST_COUNT_DIR)
#undef WEFT_TEST_COUNT_DIR
        CHECK(xcount == WEFT_DEFAULT_LIBRARY_ABSOLUTE_DIR_COUNT);
    }
    /* Policy decisions and default paths never reference removed public
     * forced classification knobs. */
    {
        weft_loader_policy p;
        char err[128];
        CHECK(init_default_policy(&p) == WEFT_OK);
        CHECK(weft_loader_decide(&p, "libxcb-render.so.0", NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);
        CHECK(weft_loader_decide(&p, "libxcb-render-util.so.0", NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);
        CHECK(weft_loader_decide(&p, "libstdc++.so.6", NULL, err,
                                 sizeof(err)) == WEFT_LOAD_DECISION_EMULATED);
        CHECK(weft_loader_decide(&p, "libc.so.6", NULL, err, sizeof(err)) ==
              WEFT_LOAD_DECISION_WRAPPED);
        weft_loader_policy_free(&p);
    }
}

int main(void)
{
    test_system_default_classification();
    test_token_boundaries();
    test_invalid_inputs_and_errors();
    test_policy_lifecycle_paths();
    test_explicit_search_paths_only();
    test_default_search_paths_contract();

    if (g_failures) {
        fprintf(stderr, "loader_policy: %d/%d checks FAILED\n", g_failures,
                g_checks);
        return 1;
    }
    printf("loader_policy: all %d checks passed\n", g_checks);
    return 0;
}
