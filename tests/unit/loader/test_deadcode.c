/*
 * Task 5.1/5.3 static production-contract checks (red until 5.3 lands).
 *
 * This test is intentionally a separate CTest target (unit_loader_deadcode)
 * from unit_loader_policy so that task 5.2 can run/green `ctest -R loader_policy`
 * independently while the dead-code/policy-wiring contract remains red until
 * task 5.3 removes unused modules/heuristics and wires the single policy path.
 */
#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static int path_join(char *out, size_t cap, const char *root,
                     const char *rel)
{
    int n = snprintf(out, cap, "%s/%s", root, rel);
    return n > 0 && (size_t)n < cap;
}

static int root_has_policy(const char *root)
{
    char probe[PATH_MAX];
    if (root == NULL || root[0] == '\0')
        return 0;
    return path_join(probe, sizeof(probe), root, "src/loader/policy.c") &&
           access(probe, R_OK) == 0;
}

/* Robust repository root discovery: explicit env override, compile-time
 * __FILE__ (absolute or relative/resolved), then cwd/PWD parent climbing.  This
 * keeps the test working with an out-of-tree CMake build directory without
 * requiring CMake compile definitions. */
static int locate_repo_root(char *out, size_t cap)
{
    const char *env_names[] = {"WEFT_REPO_ROOT", "WEFT_SOURCE_DIR",
                               "PROJECT_SOURCE_DIR", NULL};
    char candidate[PATH_MAX];
    char resolved[PATH_MAX];
    const char *file = __FILE__;
    const char *suffix = "/tests/unit/loader/test_deadcode.c";
    size_t flen;
    size_t slen;

    out[0] = '\0';
    for (int i = 0; env_names[i] != NULL; i++) {
        const char *v = getenv(env_names[i]);
        if (v != NULL && root_has_policy(v)) {
            snprintf(out, cap, "%s", v);
            return 1;
        }
    }

    if (file != NULL && file[0] != '\0') {
        if (realpath(file, resolved) != NULL) {
            size_t rlen = strlen(resolved);
            slen = strlen(suffix);
            if (rlen > slen && strcmp(resolved + rlen - slen, suffix) == 0) {
                size_t rootlen = rlen - slen;
                if (rootlen < cap) {
                    memcpy(candidate, resolved, rootlen);
                    candidate[rootlen] = '\0';
                    if (root_has_policy(candidate)) {
                        snprintf(out, cap, "%s", candidate);
                        return 1;
                    }
                }
            }
        }
        flen = strlen(file);
        slen = strlen(suffix);
        if (flen > slen && strcmp(file + flen - slen, suffix) == 0) {
            size_t rootlen = flen - slen;
            if (rootlen < cap) {
                memcpy(candidate, file, rootlen);
                candidate[rootlen] = '\0';
                if (root_has_policy(candidate)) {
                    snprintf(out, cap, "%s", candidate);
                    return 1;
                }
            }
        }
    }

    {
        const char *bases[2] = {NULL, getenv("PWD")};
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd)) != NULL)
            bases[0] = cwd;
        for (int b = 0; b < 2; b++) {
            if (bases[b] == NULL || bases[b][0] == '\0')
                continue;
            snprintf(cwd, sizeof(cwd), "%s", bases[b]);
            for (;;) {
                if (root_has_policy(cwd)) {
                    snprintf(out, cap, "%s", cwd);
                    return 1;
                }
                {
                    char *slash = strrchr(cwd, '/');
                    if (slash == NULL || strcmp(cwd, "/") == 0)
                        break;
                    if (slash == cwd)
                        cwd[1] = '\0';
                    else
                        *slash = '\0';
                }
            }
        }
    }
    return 0;
}

static char *read_text_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long sz;
    size_t n;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

/* Replace comments and string/char literals with spaces so static wiring
 * checks only see real code tokens (comments cannot accidentally turn green). */
static char *strip_c_comments_and_literals(const char *src)
{
    size_t n = strlen(src);
    char *out = (char *)malloc(n + 1);
    size_t i = 0;
    size_t o = 0;
    enum { ST_CODE, ST_LINE, ST_BLOCK, ST_STRING, ST_CHAR } state = ST_CODE;

    if (!out)
        return NULL;
    while (i < n) {
        char c = src[i];
        char d = (i + 1 < n) ? src[i + 1] : '\0';
        switch (state) {
        case ST_CODE:
            if (c == '/' && d == '/') {
                out[o++] = ' ';
                i += 2;
                state = ST_LINE;
            } else if (c == '/' && d == '*') {
                out[o++] = ' ';
                i += 2;
                state = ST_BLOCK;
            } else if (c == '"') {
                out[o++] = ' ';
                i++;
                state = ST_STRING;
            } else if (c == '\'') {
                out[o++] = ' ';
                i++;
                state = ST_CHAR;
            } else {
                out[o++] = c;
                i++;
            }
            break;
        case ST_LINE:
            if (c == '\n') {
                out[o++] = '\n';
                state = ST_CODE;
            } else {
                out[o++] = ' ';
            }
            i++;
            break;
        case ST_BLOCK:
            if (c == '*' && d == '/') {
                out[o++] = ' ';
                i += 2;
                state = ST_CODE;
            } else {
                out[o++] = (c == '\n') ? '\n' : ' ';
                i++;
            }
            break;
        case ST_STRING:
        case ST_CHAR:
            if (c == '\\' && i + 1 < n) {
                out[o++] = ' ';
                out[o++] = ' ';
                i += 2;
            } else if ((state == ST_STRING && c == '"') ||
                       (state == ST_CHAR && c == '\'')) {
                out[o++] = ' ';
                i++;
                state = ST_CODE;
            } else {
                out[o++] = (c == '\n') ? '\n' : ' ';
                i++;
            }
            break;
        }
    }
    out[o] = '\0';
    return out;
}

static int is_ident_char(char c)
{
    return isalnum((unsigned char)c) || c == '_';
}

static int source_has_token(const char *path, const char *token)
{
    char *text = read_text_file(path);
    char *clean;
    const char *p;
    size_t tlen;
    int found = 0;

    if (!text)
        return 0;
    clean = strip_c_comments_and_literals(text);
    free(text);
    if (!clean)
        return 0;
    tlen = strlen(token);
    p = clean;
    while ((p = strstr(p, token)) != NULL) {
        int left_ok = (p == clean) || !is_ident_char(p[-1]);
        int right_ok = !is_ident_char(p[tlen]);
        if (left_ok && right_ok) {
            found = 1;
            break;
        }
        p += tlen;
    }
    free(clean);
    return found;
}

static int file_contains_code_token(const char *root, const char *rel,
                                    const char *token)
{
    char path[PATH_MAX];
    if (!path_join(path, sizeof(path), root, rel))
        return 0;
    return source_has_token(path, token);
}

static int prefix_has_control_keyword(const char *start, const char *end)
{
    static const char *const keywords[] = {
        "return", "if", "while", "for", "switch", "case", NULL,
    };
    for (int k = 0; keywords[k] != NULL; k++) {
        size_t klen = strlen(keywords[k]);
        const char *p = start;
        while (p + klen <= end) {
            if ((p == start || !is_ident_char(p[-1])) &&
                memcmp(p, keywords[k], klen) == 0 &&
                (p + klen == end || !is_ident_char(p[klen])))
                return 1;
            p++;
        }
    }
    return 0;
}

/* A text occurrence of `weft_loader_decide(` in a production .c file is a
 * declaration/prototype rather than a call only if it starts a statement
 * ("type name(") with no initializer/condition/return/operator marker. */
static int line_prefix_is_declaration(const char *clean, const char *tok)
{
    const char *start = tok;
    const char *p;

    while (start > clean && start[-1] != '\n' && start[-1] != ';' &&
           start[-1] != '{' && start[-1] != '}')
        start--;
    p = start;
    while (p < tok && isspace((unsigned char)*p))
        p++;
    if (p == tok)
        return 0; /* standalone call statement */
    if (prefix_has_control_keyword(start, tok))
        return 0;
    for (p = start; p < tok; p++) {
        if (strchr("=(,!?:&|+-*", *p) != NULL)
            return 0;
    }
    return 1;
}

/* Return 1 if stripped code contains an actual call `weft_loader_decide(`
 * rather than a comment, string, declaration, or prototype. */
static int source_calls_policy_decide(const char *path)
{
    char *text = read_text_file(path);
    char *clean;
    const char *tok;
    const char *needle = "weft_loader_decide";
    size_t nlen = strlen(needle);
    int found = 0;

    if (!text)
        return 0;
    clean = strip_c_comments_and_literals(text);
    free(text);
    if (!clean)
        return 0;
    tok = clean;
    while ((tok = strstr(tok, needle)) != NULL) {
        int left_ok = (tok == clean) || !is_ident_char(tok[-1]);
        const char *after = tok + nlen;
        while (*after != '\0' && isspace((unsigned char)*after))
            after++;
        if (left_ok && *after == '(' &&
            !line_prefix_is_declaration(clean, tok)) {
            found = 1;
            break;
        }
        tok += nlen;
    }
    free(clean);
    return found;
}

static int scan_dir_for_policy_call(const char *root, const char *rel_dir,
                                    int *found);

static int scan_file_for_policy_call(const char *root, const char *rel,
                                     int *found)
{
    char full[PATH_MAX];
    char self[PATH_MAX];
    size_t len;

    if (!path_join(full, sizeof(full), root, rel))
        return 0;
    if (!path_join(self, sizeof(self), root, "src/loader/policy.c"))
        return 0;
    len = strlen(full);
    if (len >= 2 && strcmp(full + len - 2, ".c") == 0 &&
        strcmp(full, self) != 0) {
        if (source_calls_policy_decide(full)) {
            *found = 1;
            return 1;
        }
    }
    return 0;
}

static int scan_dir_for_policy_call(const char *root, const char *rel_dir,
                                    int *found)
{
    char dirpath[PATH_MAX];
    DIR *d;
    struct dirent *e;

    if (*found)
        return 1;
    if (!path_join(dirpath, sizeof(dirpath), root, rel_dir) ||
        !(d = opendir(dirpath)))
        return 0;
    while ((e = readdir(d)) != NULL) {
        char child_rel[PATH_MAX];
        char child_full[PATH_MAX];
        struct stat st;
        int n;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        n = snprintf(child_rel, sizeof(child_rel), "%s/%s", rel_dir,
                     e->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child_rel))
            continue;
        if (!path_join(child_full, sizeof(child_full), root, child_rel))
            continue;
        if (lstat(child_full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            scan_dir_for_policy_call(root, child_rel, found);
        } else if (S_ISREG(st.st_mode)) {
            scan_file_for_policy_call(root, child_rel, found);
        }
        if (*found) {
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return *found;
}

static void test_dead_code_contract(void)
{
    char root[PATH_MAX];
    char path[PATH_MAX];
    static const char *const forbidden_policy_tokens[] = {
        "forced_wrapped", "forced_emulated", "optional_wrapped",
        "optional_emulated", "allow_wrapped_fallback_emulated",
        "weft_loader_symbol_missing",
    };
    static const char *const policy_files[] = {
        "src/loader/policy.c",
        "src/loader/weft_loader.h",
    };
    static const char *const scan_dirs[] = {
        "src/loader",
        "src/api",
        "third_party/box64/libweft",
        "third_party/box64/src/librarian",
    };
    static const char *const scan_files[] = {
        "third_party/box64/src/elfs/elfloader.c",
    };
    size_t i;
    int wired = 0;

    CHECK(locate_repo_root(root, sizeof(root)) == 1);
    if (root[0] == '\0') {
        fprintf(stderr, "loader_deadcode: cannot locate repo root\n");
        return;
    }

    /* 5.3 deletes the unconnected lifecycle helper entirely.  Runtime check
     * keeps the test alive and red before 5.3 lands. */
    CHECK(path_join(path, sizeof(path), root,
                    "src/loader/dl_lifecycle.c") &&
          access(path, F_OK) != 0);
    CHECK(path_join(path, sizeof(path), root,
                    "src/loader/dl_lifecycle.h") &&
          access(path, F_OK) != 0);

    /* The only policy decision must be wired into real production loading
     * code.  Comments/strings are stripped and declarations rejected. */
    for (i = 0; i < sizeof(scan_dirs) / sizeof(scan_dirs[0]); i++)
        scan_dir_for_policy_call(root, scan_dirs[i], &wired);
    for (i = 0; i < sizeof(scan_files) / sizeof(scan_files[0]); i++)
        scan_file_for_policy_call(root, scan_files[i], &wired);
    CHECK(wired == 1);

    /* Unimplemented forced/optional policy branches must not remain in code.
     * docs/* promises are tracked by task 5.8, not this 5.3 contract. */
    for (i = 0; i < sizeof(forbidden_policy_tokens) /
                        sizeof(forbidden_policy_tokens[0]);
         i++) {
        for (size_t j = 0; j < sizeof(policy_files) /
                                    sizeof(policy_files[0]);
             j++) {
            CHECK(!file_contains_code_token(root, policy_files[j],
                                            forbidden_policy_tokens[i]));
        }
    }

    /* Global prefer_emulated and path-with-slash precise heuristics gone. */
    CHECK(!file_contains_code_token(
        root, "third_party/box64/libweft/weft_engine.c", "prefer_emulated"));
    CHECK(!file_contains_code_token(
        root, "third_party/box64/src/librarian/library.c", "prefer_emulated"));
    CHECK(!file_contains_code_token(
        root, "third_party/box64/src/librarian/library.c", "precise"));
}

int main(void)
{
    test_dead_code_contract();
    if (g_failures) {
        fprintf(stderr, "loader_deadcode: %d/%d checks FAILED\n", g_failures,
                g_checks);
        return 1;
    }
    printf("loader_deadcode: all %d checks passed\n", g_checks);
    return 0;
}
