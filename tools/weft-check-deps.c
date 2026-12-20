/*
 * weft-check-deps.c -- pre-flight dependency/symbol checker for x86_64 ELF
 * shared libraries loaded by the Weft engine.
 *
 * Usage:
 *   weft-check-deps <guest.so> [--library-paths <paths>] [--json]
 *
 * The tool:
 *   1. Parses the root ELF64 x86_64 shared object's dynamic section and
 *      recursively resolves DT_NEEDED dependencies using only explicit
 *      --library-paths, the requesting library's DT_RPATH/DT_RUNPATH with
 *      $ORIGIN expansion, and the built-in guest default directories. Host
 *      LD_LIBRARY_PATH / LD_PRELOAD are never consulted.
 *   2. Classifies each library via the Weft loader policy module
 *      (wrapped native vs emulated x86_64).
 *   3. Reports unresolved/missing dependencies and undefined symbols that are
 *      not provided by any loaded guest library, wrapped system library, or
 *      host fallback. Weak undefined symbols are ignored.
 *   4. Optionally loads the real libweft-engine.so (resolved dynamically from
 *      WEFT_ENGINE_PATH, WEFT_BUILD_DIR, or ./build) and verifies that the
 *      root library actually opens with weft_engine_dlopen(RTLD_NOW),
 *      capturing weft_engine_dlerror() on failure.
 *
 * Exit status:
 *   0  root library and dependencies checked OK (and engine verification OK,
 *      if an engine was found)
 *   1  missing dependency, unresolved symbol, policy failure, or engine load
 *      failure
 *   2  usage error, unreadable/invalid root library, or setup failure
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "weft_engine.h"
#include "loader/weft_loader.h"

/* ------------------------------------------------------------------------- */
/* Small utilities                                                           */
/* ------------------------------------------------------------------------- */

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "weft-check-deps: out of memory\n");
        exit(2);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "weft-check-deps: out of memory\n");
        exit(2);
    }
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n;
    char *copy;

    if (!s)
        return NULL;
    n = strlen(s);
    copy = (char *)xmalloc(n + 1);
    memcpy(copy, s, n + 1);
    return copy;
}

static char *xstrndup(const char *s, size_t n)
{
    char *copy = (char *)xmalloc(n + 1);
    memcpy(copy, s, n);
    copy[n] = '\0';
    return copy;
}

static const char *path_basename(const char *path)
{
    const char *slash;

    if (!path)
        return "";
    slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static char *path_dirname_dup(const char *path)
{
    const char *slash;

    if (!path || !path[0])
        return xstrdup(".");
    slash = strrchr(path, '/');
    if (!slash)
        return xstrdup(".");
    if (slash == path)
        return xstrdup("/");
    return xstrndup(path, (size_t)(slash - path));
}

static char *canonical_path_dup(const char *path)
{
    char resolved[PATH_MAX];

    if (realpath(path, resolved) != NULL)
        return xstrdup(resolved);
    return xstrdup(path);
}

/* ------------------------------------------------------------------------- */
/* Read-only ELF64 parsing                                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *name;
    int weak;
} SymName;

typedef struct {
    char *soname;
    char *rpath;
    char *runpath;
    char **needed;
    size_t nneeded;
    SymName *defined;
    size_t ndefined;
    SymName *undefined;
    size_t nundefined;
} ElfInfo;

static void free_elf_info(ElfInfo *info)
{
    size_t i;

    if (!info)
        return;
    free(info->soname);
    free(info->rpath);
    free(info->runpath);
    for (i = 0; i < info->nneeded; i++)
        free(info->needed[i]);
    free(info->needed);
    for (i = 0; i < info->ndefined; i++)
        free(info->defined[i].name);
    free(info->defined);
    for (i = 0; i < info->nundefined; i++)
        free(info->undefined[i].name);
    free(info->undefined);
    memset(info, 0, sizeof(*info));
}

static void append_needed(ElfInfo *info, const char *s)
{
    info->needed = (char **)xrealloc(info->needed,
                                     (info->nneeded + 1) * sizeof(char *));
    info->needed[info->nneeded++] = xstrdup(s);
}

static void append_sym(SymName **arr, size_t *count, const char *s, int weak)
{
    *arr = (SymName *)xrealloc(*arr, (*count + 1) * sizeof(SymName));
    (*arr)[*count].name = xstrdup(s);
    (*arr)[*count].weak = weak;
    (*count)++;
}

static int read_whole_file(const char *path, uint8_t **out, size_t *outlen,
                           char *errbuf, size_t errlen)
{
    int fd;
    struct stat st;
    uint8_t *buf;
    size_t total = 0;

    *out = NULL;
    *outlen = 0;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(errbuf, errlen, "cannot open %s: %s", path, strerror(errno));
        return 0;
    }
    if (fstat(fd, &st) != 0) {
        snprintf(errbuf, errlen, "cannot stat %s: %s", path, strerror(errno));
        close(fd);
        return 0;
    }
    if (!S_ISREG(st.st_mode)) {
        snprintf(errbuf, errlen, "%s is not a regular file", path);
        close(fd);
        return 0;
    }
    if (st.st_size <= 0 || (uint64_t)st.st_size > (uint64_t)512 * 1024 * 1024) {
        snprintf(errbuf, errlen, "%s has an unsupported size", path);
        close(fd);
        return 0;
    }
    buf = (uint8_t *)xmalloc((size_t)st.st_size);
    while (total < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + total, (size_t)st.st_size - total);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            snprintf(errbuf, errlen, "cannot read %s: %s", path,
                     strerror(errno));
            free(buf);
            close(fd);
            return 0;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    if (total != (size_t)st.st_size) {
        snprintf(errbuf, errlen, "short read on %s", path);
        free(buf);
        return 0;
    }
    *out = buf;
    *outlen = total;
    return 1;
}

static const char *strtab_at(const uint8_t *buf, size_t filelen,
                             const Elf64_Shdr *strsec, uint64_t off,
                             size_t *len_out)
{
    const char *s;
    size_t remain;

    if (!strsec || strsec->sh_offset > filelen ||
        strsec->sh_size > filelen - strsec->sh_offset)
        return NULL;
    if (off >= strsec->sh_size)
        return NULL;
    remain = (size_t)(strsec->sh_size - off);
    s = (const char *)(buf + strsec->sh_offset + off);
    if (!memchr(s, '\0', remain))
        return NULL;
    if (len_out)
        *len_out = strlen(s);
    return s;
}

static int parse_elf(const uint8_t *buf, size_t filelen, ElfInfo *info,
                     char *errbuf, size_t errlen)
{
    Elf64_Ehdr ehdr;
    uint64_t shoff;
    uint16_t shnum, shentsize;
    int saw_dynamic = 0;
    uint16_t i;

    memset(info, 0, sizeof(*info));
    if (filelen < sizeof(Elf64_Ehdr)) {
        snprintf(errbuf, errlen, "file too small to be an ELF64 header");
        return 0;
    }
    memcpy(&ehdr, buf, sizeof(ehdr));
    if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0) {
        snprintf(errbuf, errlen, "not an ELF file");
        return 0;
    }
    if (ehdr.e_ident[EI_CLASS] != ELFCLASS64) {
        snprintf(errbuf, errlen, "not an ELF64 object");
        return 0;
    }
    if (ehdr.e_ident[EI_DATA] != ELFDATA2LSB) {
        snprintf(errbuf, errlen, "not a little-endian ELF object");
        return 0;
    }
    if (ehdr.e_machine != EM_X86_64) {
        snprintf(errbuf, errlen, "not an x86_64 ELF object (e_machine=%u)",
                 (unsigned)ehdr.e_machine);
        return 0;
    }
    if (ehdr.e_type != ET_DYN && ehdr.e_type != ET_EXEC) {
        snprintf(errbuf, errlen, "unsupported ELF type %u",
                 (unsigned)ehdr.e_type);
        return 0;
    }
    if (ehdr.e_shoff == 0 || ehdr.e_shnum == 0 ||
        ehdr.e_shentsize != sizeof(Elf64_Shdr)) {
        snprintf(errbuf, errlen, "missing or invalid section header table");
        return 0;
    }
    shoff = ehdr.e_shoff;
    shnum = ehdr.e_shnum;
    shentsize = ehdr.e_shentsize;
    if (shoff > filelen ||
        (uint64_t)shnum * shentsize > filelen - (size_t)shoff) {
        snprintf(errbuf, errlen,
                 "section header table extends past end of file");
        return 0;
    }

    for (i = 0; i < shnum; i++) {
        Elf64_Shdr sh;
        memcpy(&sh, buf + (size_t)shoff + (size_t)i * shentsize, sizeof(sh));

        if (sh.sh_type == SHT_DYNAMIC) {
            Elf64_Shdr strsec;
            uint32_t link = sh.sh_link;
            uint64_t count, j;

            saw_dynamic = 1;
            if (link >= shnum) {
                snprintf(errbuf, errlen,
                         "dynamic section has invalid string table link");
                free_elf_info(info);
                return 0;
            }
            memcpy(&strsec, buf + (size_t)shoff + (size_t)link * shentsize,
                   sizeof(strsec));
            if (sh.sh_offset > filelen ||
                sh.sh_size > filelen - sh.sh_offset) {
                snprintf(errbuf, errlen,
                         "dynamic section extends past end of file");
                free_elf_info(info);
                return 0;
            }
            count = sh.sh_size / sizeof(Elf64_Dyn);
            for (j = 0; j < count; j++) {
                Elf64_Dyn dyn;
                const char *s;

                memcpy(&dyn, buf + (size_t)sh.sh_offset +
                                (size_t)j * sizeof(Elf64_Dyn),
                       sizeof(dyn));
                if (dyn.d_tag == DT_NULL)
                    break;
                switch (dyn.d_tag) {
                case DT_NEEDED:
                    s = strtab_at(buf, filelen, &strsec, dyn.d_un.d_val,
                                  NULL);
                    if (!s) {
                        snprintf(errbuf, errlen,
                                 "DT_NEEDED string offset out of range");
                        free_elf_info(info);
                        return 0;
                    }
                    append_needed(info, s);
                    break;
                case DT_SONAME:
                    s = strtab_at(buf, filelen, &strsec, dyn.d_un.d_val,
                                  NULL);
                    if (s) {
                        free(info->soname);
                        info->soname = xstrdup(s);
                    }
                    break;
                case DT_RPATH:
                    s = strtab_at(buf, filelen, &strsec, dyn.d_un.d_val,
                                  NULL);
                    if (s) {
                        free(info->rpath);
                        info->rpath = xstrdup(s);
                    }
                    break;
                case DT_RUNPATH:
                    s = strtab_at(buf, filelen, &strsec, dyn.d_un.d_val,
                                  NULL);
                    if (s) {
                        free(info->runpath);
                        info->runpath = xstrdup(s);
                    }
                    break;
                default:
                    break;
                }
            }
        } else if (sh.sh_type == SHT_DYNSYM) {
            Elf64_Shdr strsec;
            uint32_t link = sh.sh_link;
            uint64_t count, j;

            if (link >= shnum) {
                snprintf(errbuf, errlen,
                         "dynsym section has invalid string table link");
                free_elf_info(info);
                return 0;
            }
            memcpy(&strsec, buf + (size_t)shoff + (size_t)link * shentsize,
                   sizeof(strsec));
            if (sh.sh_offset > filelen ||
                sh.sh_size > filelen - sh.sh_offset) {
                snprintf(errbuf, errlen,
                         "dynsym section extends past end of file");
                free_elf_info(info);
                return 0;
            }
            count = sh.sh_size / sizeof(Elf64_Sym);
            for (j = 0; j < count; j++) {
                Elf64_Sym sym;
                const char *name;
                unsigned char bind;
                int weak;

                memcpy(&sym, buf + (size_t)sh.sh_offset +
                                (size_t)j * sizeof(Elf64_Sym),
                       sizeof(sym));
                name = strtab_at(buf, filelen, &strsec, sym.st_name, NULL);
                if (!name || !name[0])
                    continue;
                bind = ELF64_ST_BIND(sym.st_info);
                weak = (bind == STB_WEAK);
                if (sym.st_shndx == SHN_UNDEF) {
                    if (bind == STB_GLOBAL || bind == STB_WEAK)
                        append_sym(&info->undefined, &info->nundefined,
                                   name, weak);
                } else {
                    if (bind == STB_GLOBAL || bind == STB_WEAK || bind == 10)
                        append_sym(&info->defined, &info->ndefined,
                                   name, weak);
                }
            }
        }
    }

    if (!saw_dynamic) {
        snprintf(errbuf, errlen, "no ELF dynamic section found");
        free_elf_info(info);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Library graph and symbol analysis                                         */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *path;      /* canonical path */
    char *soname;    /* DT_SONAME or basename */
    int decision;    /* WEFT_LOAD_DECISION_* */
    int allow_fallback;
    char *policy_error;
    int is_root;
    ElfInfo info;
} LoadedLib;

typedef struct {
    char *requester;
    char *name;
    char *resolved;
    int decision;
    int resolved_ok;
} DepEdge;

typedef struct {
    char *requester;
    char *dep;
} MissingDep;

typedef struct {
    char *library;
    char *symbol;
} MissingSym;

typedef struct {
    LoadedLib *libs;
    size_t nlibs;
    size_t caplibs;
    DepEdge *edges;
    size_t nedges;
    MissingDep *missing_deps;
    size_t nmissing_deps;
    MissingSym *missing_syms;
    size_t nmissing_syms;
    int policy_failed;
} Analysis;

static LoadedLib *find_loaded_lib(Analysis *a, const char *canon_path)
{
    size_t i;

    for (i = 0; i < a->nlibs; i++) {
        if (strcmp(a->libs[i].path, canon_path) == 0)
            return &a->libs[i];
    }
    return NULL;
}

static LoadedLib *add_loaded_lib(Analysis *a, const char *canon_path,
                                 ElfInfo *info, int decision,
                                 int allow_fallback, const char *policy_error,
                                 int is_root)
{
    LoadedLib *lib;

    if (a->nlibs == a->caplibs) {
        a->caplibs = a->caplibs ? a->caplibs * 2 : 8;
        a->libs = (LoadedLib *)xrealloc(a->libs,
                                        a->caplibs * sizeof(LoadedLib));
    }
    lib = &a->libs[a->nlibs++];
    memset(lib, 0, sizeof(*lib));
    lib->path = xstrdup(canon_path);
    lib->soname = xstrdup(info && info->soname ? info->soname
                                               : path_basename(canon_path));
    lib->decision = decision;
    lib->allow_fallback = allow_fallback;
    lib->policy_error = policy_error ? xstrdup(policy_error) : NULL;
    lib->is_root = is_root;
    if (info)
        lib->info = *info; /* ownership transferred */
    return lib;
}

static void add_edge(Analysis *a, const char *requester, const char *name,
                     const char *resolved, int decision, int resolved_ok)
{
    DepEdge *e;

    a->edges = (DepEdge *)xrealloc(a->edges,
                                   (a->nedges + 1) * sizeof(DepEdge));
    e = &a->edges[a->nedges++];
    memset(e, 0, sizeof(*e));
    e->requester = xstrdup(requester);
    e->name = xstrdup(name);
    e->resolved = resolved ? xstrdup(resolved) : NULL;
    e->decision = decision;
    e->resolved_ok = resolved_ok;
}

static void add_missing_dep(Analysis *a, const char *requester, const char *dep)
{
    MissingDep *m;

    a->missing_deps = (MissingDep *)xrealloc(
        a->missing_deps, (a->nmissing_deps + 1) * sizeof(MissingDep));
    m = &a->missing_deps[a->nmissing_deps++];
    m->requester = xstrdup(requester);
    m->dep = xstrdup(dep);
}

static void add_missing_sym(Analysis *a, const char *library, const char *sym)
{
    MissingSym *m;

    a->missing_syms = (MissingSym *)xrealloc(
        a->missing_syms, (a->nmissing_syms + 1) * sizeof(MissingSym));
    m = &a->missing_syms[a->nmissing_syms++];
    m->library = xstrdup(library);
    m->symbol = xstrdup(sym);
}

/* Built-in guest library search directories (matches engine defaults). */
static const char *const k_default_guest_dirs[] = {
    "/lib/x86_64-linux-gnu",
    "/usr/lib/x86_64-linux-gnu",
    "/usr/x86_64-linux-gnu/lib",
    "/usr/lib/box64-x86_64-linux-gnu",
    "/opt/box64/lib64",
    "/usr/gnemul/lat-x86_64/lib/x86_64-linux-gnu",
    "/usr/gnemul/lat-x86_64/usr/lib/x86_64-linux-gnu",
    NULL
};

static const char *default_guest_path_string(void)
{
    static char *cached = NULL;
    if (!cached) {
        size_t i;
        size_t len = 0;
        for (i = 0; k_default_guest_dirs[i]; i++)
            len += strlen(k_default_guest_dirs[i]) + 1;
        cached = (char *)xmalloc(len + 1);
        cached[0] = '\0';
        for (i = 0; k_default_guest_dirs[i]; i++) {
            if (i)
                strcat(cached, ":");
            strcat(cached, k_default_guest_dirs[i]);
        }
    }
    return cached;
}

static int resolve_library_path(const char *soname, const char *origin,
                                const char *rpath, const char *runpath,
                                const char *explicit_paths, char *outbuf,
                                size_t outlen)
{
    const char *defaults = default_guest_path_string();

    outbuf[0] = '\0';
    /* Direct path (with optional $ORIGIN) or explicit configured paths. */
    if (weft_loader_find_library(explicit_paths, soname, origin, outbuf,
                                 outlen) == WEFT_OK)
        return 1;
    if (rpath && rpath[0] &&
        weft_loader_find_library(rpath, soname, origin, outbuf, outlen) ==
            WEFT_OK)
        return 1;
    if (runpath && runpath[0] &&
        weft_loader_find_library(runpath, soname, origin, outbuf, outlen) ==
            WEFT_OK)
        return 1;
    if (origin && origin[0] &&
        weft_loader_find_library(origin, soname, origin, outbuf, outlen) ==
            WEFT_OK)
        return 1;
    if (weft_loader_find_library(defaults, soname, origin, outbuf, outlen) ==
        WEFT_OK)
        return 1;
    outbuf[0] = '\0';
    return 0;
}

static int load_dependency(Analysis *a, const weft_loader_policy *policy,
                           const char *explicit_paths, const LoadedLib *parent,
                           const char *needed, const char *origin)
{
    char found[PATH_MAX];
    char *canon;
    char errbuf[512];
    int allow_fb = 0;
    weft_load_decision decision;
    ElfInfo info;
    char parse_err[256];

    if (!resolve_library_path(needed, origin, parent->info.rpath,
                              parent->info.runpath, explicit_paths, found,
                              sizeof(found))) {
        add_edge(a, parent->path, needed, NULL, WEFT_LOAD_DECISION_ERROR, 0);
        add_missing_dep(a, parent->path, needed);
        return 1;
    }

    canon = canonical_path_dup(found);
    decision = weft_loader_decide(policy, found, &allow_fb, errbuf,
                                  sizeof(errbuf));

    {
        LoadedLib *existing = find_loaded_lib(a, canon);
        if (existing) {
            add_edge(a, parent->path, needed, canon, existing->decision, 1);
            free(canon);
            return 1;
        }
    }

    memset(&info, 0, sizeof(info));
    {
        uint8_t *buf = NULL;
        size_t len = 0;
        int ok = read_whole_file(canon, &buf, &len, parse_err,
                                 sizeof(parse_err));
        if (ok)
            ok = parse_elf(buf, len, &info, parse_err, sizeof(parse_err));
        free(buf);
        if (!ok) {
            fprintf(stderr, "weft-check-deps: failed to parse %s: %s\n",
                    canon, parse_err);
            add_edge(a, parent->path, needed, canon, WEFT_LOAD_DECISION_ERROR,
                     0);
            add_missing_dep(a, parent->path, needed);
            free(canon);
            return 1;
        }
    }

    if (decision == WEFT_LOAD_DECISION_ERROR) {
        a->policy_failed = 1;
        add_edge(a, parent->path, needed, canon, decision, 1);
        add_loaded_lib(a, canon, &info, decision, allow_fb, errbuf, 0);
        free(canon);
        return 1;
    }

    add_edge(a, parent->path, needed, canon, decision, 1);
    add_loaded_lib(a, canon, &info, decision, allow_fb, NULL, 0);
    free(canon);
    return 1;
}

/* Wrapped system library fallback whitelist for common runtime symbols.
 * The primary check is the resolved wrapped ELF's own dynamic symbol table
 * plus host dlsym(); this list covers symbols supplied implicitly by the
 * runtime/compiler or omitted from minimal guest system images. */
static int wrapped_symbol_whitelist(const char *name)
{
    static const char *const k_list[] = {
        "__libc_start_main", "__cxa_finalize", "__cxa_atexit",
        "__gmon_start__", "_ITM_deregisterTMCloneTable",
        "_ITM_registerTMCloneTable", "__stack_chk_fail",
        "__stack_chk_guard", "__errno_location", "__tls_get_addr",
        "__ctype_b_loc", "__ctype_tolower_loc", "__ctype_toupper_loc",
        "exit", "_exit", "_Exit", "abort", "malloc", "calloc", "realloc",
        "free", "memcpy", "memmove", "memset", "memcmp", "strlen", "strcmp",
        "strncmp", "strcpy", "strncpy", "strdup", "strcat", "strchr",
        "strrchr", "strstr", "printf", "fprintf", "sprintf", "snprintf",
        "puts", "fputs", "fwrite", "fread", "fopen", "fclose", "fflush",
        "write", "read", "open", "close", "getenv", "setenv", "unsetenv",
        "pthread_mutex_lock", "pthread_mutex_unlock", "pthread_mutex_init",
        "pthread_create", "pthread_join", "pthread_once", "pthread_key_create",
        "pthread_getspecific", "pthread_setspecific", "dlopen", "dlsym",
        "dlclose", "dlerror", "dlinfo", "__dso_handle", NULL
    };
    size_t i;

    for (i = 0; k_list[i]; i++) {
        if (strcmp(k_list[i], name) == 0)
            return 1;
    }
    return 0;
}

static int any_wrapped(const Analysis *a)
{
    size_t i;

    for (i = 0; i < a->nlibs; i++) {
        if (a->libs[i].decision == WEFT_LOAD_DECISION_WRAPPED)
            return 1;
    }
    return 0;
}

static int host_symbol_exists(const char *name)
{
    void *p;

    if (!name || !name[0])
        return 0;
    dlerror();
    p = dlsym(RTLD_DEFAULT, name);
    if (p != NULL)
        return 1;
    return dlerror() == NULL;
}

static const ElfInfo *find_defining_info(const Analysis *a, const char *name)
{
    size_t i, j;

    for (i = 0; i < a->nlibs; i++) {
        const ElfInfo *info = &a->libs[i].info;
        for (j = 0; j < info->ndefined; j++) {
            if (strcmp(info->defined[j].name, name) == 0)
                return info;
        }
    }
    return NULL;
}

static void analyze_symbols(Analysis *a)
{
    size_t i, j;
    int have_wrapped = any_wrapped(a);

    for (i = 0; i < a->nlibs; i++) {
        const LoadedLib *lib = &a->libs[i];
        const ElfInfo *info = &lib->info;

        if (lib->decision == WEFT_LOAD_DECISION_WRAPPED)
            continue;
        if (lib->decision == WEFT_LOAD_DECISION_ERROR)
            continue;

        for (j = 0; j < info->nundefined; j++) {
            const SymName *u = &info->undefined[j];
            if (u->weak)
                continue;
            if (find_defining_info(a, u->name) != NULL)
                continue;
            if (have_wrapped &&
                (wrapped_symbol_whitelist(u->name) ||
                 host_symbol_exists(u->name)))
                continue;
            add_missing_sym(a, lib->path, u->name);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Engine verification                                                       */
/* ------------------------------------------------------------------------- */

typedef struct {
    int ran;
    int ok;
    char error[1024];
} EngineResult;

static void *find_engine_handle(void)
{
    const char *env_path = getenv("WEFT_ENGINE_PATH");
    const char *build_dir = getenv("WEFT_BUILD_DIR");
    static char build_candidate[PATH_MAX];
    const char *candidates[5];
    int n = 0;
    int i;

    if (env_path && env_path[0])
        candidates[n++] = env_path;
    if (build_dir && build_dir[0]) {
        snprintf(build_candidate, sizeof(build_candidate),
                 "%s/libweft-engine.so", build_dir);
        candidates[n++] = build_candidate;
    }
    candidates[n++] = "./build/libweft-engine.so";
    candidates[n++] = "build/libweft-engine.so";
    candidates[n++] = "libweft-engine.so";

    for (i = 0; i < n; i++) {
        void *h;
        if (strchr(candidates[i], '/') != NULL && access(candidates[i], R_OK) != 0)
            continue;
        h = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (h)
            return h;
    }
    return NULL;
}

static int load_engine_symbol(void *h, const char *name, void *out, size_t outsz)
{
    void *sym;
    size_t n;

    dlerror();
    sym = dlsym(h, name);
    if (!sym)
        return 0;
    n = outsz < sizeof(sym) ? outsz : sizeof(sym);
    memset(out, 0, outsz);
    memcpy(out, &sym, n);
    return 1;
}

static char *build_engine_paths(const char *explicit_paths, const Analysis *a)
{
    size_t cap = 128;
    size_t len = 0;
    char *out = (char *)xmalloc(cap);
    size_t i;

    out[0] = '\0';
#define APPEND_PATH(p)                                                        \
    do {                                                                      \
        const char *_p = (p);                                                 \
        size_t _n;                                                            \
        if (_p && _p[0]) {                                                    \
            _n = strlen(_p);                                                  \
            if (len + _n + 2 > cap) {                                         \
                while (len + _n + 2 > cap)                                    \
                    cap *= 2;                                                 \
                out = (char *)xrealloc(out, cap);                             \
            }                                                                 \
            if (len > 0)                                                      \
                out[len++] = ':';                                             \
            memcpy(out + len, _p, _n);                                        \
            len += _n;                                                        \
            out[len] = '\0';                                                  \
        }                                                                     \
    } while (0)

    if (explicit_paths && explicit_paths[0])
        APPEND_PATH(explicit_paths);
    for (i = 0; i < a->nlibs; i++) {
        if (a->libs[i].decision == WEFT_LOAD_DECISION_WRAPPED)
            continue;
        {
            char *dir = path_dirname_dup(a->libs[i].path);
            APPEND_PATH(dir);
            free(dir);
        }
    }
#undef APPEND_PATH
    if (len == 0) {
        free(out);
        return NULL;
    }
    return out;
}

static void run_engine_check(const char *root_path, const char *explicit_paths,
                             const Analysis *a, EngineResult *res)
{
    void *lib;
    int (*init_fn)(const weft_engine_config *, weft_engine **) = NULL;
    void (*cleanup_fn)(weft_engine *) = NULL;
    void *(*dlopen_fn)(weft_engine *, const char *, int) = NULL;
    int (*dlclose_fn)(weft_engine *, void *) = NULL;
    const char *(*dlerror_fn)(weft_engine *) = NULL;
    weft_engine_config cfg;
    weft_engine *engine = NULL;
    char *engine_paths = NULL;
    const char *err;
    int rc;

    memset(res, 0, sizeof(*res));
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;

    lib = find_engine_handle();
    if (!lib) {
        snprintf(res->error, sizeof(res->error),
                 "libweft-engine.so not found or not loadable (set "
                 "WEFT_ENGINE_PATH or WEFT_BUILD_DIR)");
        return;
    }
    if (!load_engine_symbol(lib, "weft_engine_init", &init_fn,
                            sizeof(init_fn)) ||
        !load_engine_symbol(lib, "weft_engine_cleanup", &cleanup_fn,
                            sizeof(cleanup_fn)) ||
        !load_engine_symbol(lib, "weft_engine_dlopen", &dlopen_fn,
                            sizeof(dlopen_fn)) ||
        !load_engine_symbol(lib, "weft_engine_dlclose", &dlclose_fn,
                            sizeof(dlclose_fn)) ||
        !load_engine_symbol(lib, "weft_engine_dlerror", &dlerror_fn,
                            sizeof(dlerror_fn))) {
        snprintf(res->error, sizeof(res->error),
                 "libweft-engine.so is missing required weft_engine_* symbols");
        dlclose(lib);
        return;
    }

    res->ran = 1;
    engine_paths = build_engine_paths(explicit_paths, a);
    cfg.library_paths = engine_paths;
    cfg.dynarec = 0;
    cfg.trace = 0;
    cfg.exit_policy = WEFT_EXIT_LINUX;

    rc = init_fn(&cfg, &engine);
    if (rc != WEFT_OK || !engine) {
        err = dlerror_fn ? dlerror_fn(engine) : NULL;
        snprintf(res->error, sizeof(res->error),
                 "weft_engine_init failed (rc=%d): %s", rc,
                 (err && err[0]) ? err : "unknown error");
        if (engine && cleanup_fn)
            cleanup_fn(engine);
        free(engine_paths);
        dlclose(lib);
        return;
    }

    {
        void *handle = dlopen_fn(engine, root_path, RTLD_NOW);
        if (!handle) {
            err = dlerror_fn(engine);
            snprintf(res->error, sizeof(res->error),
                     "weft_engine_dlopen(RTLD_NOW) failed: %s",
                     (err && err[0]) ? err : "unknown error");
            res->ok = 0;
        } else {
            res->ok = 1;
            dlclose_fn(engine, handle);
        }
    }
    cleanup_fn(engine);
    free(engine_paths);
    dlclose(lib);
}

/* ------------------------------------------------------------------------- */
/* Output                                                                    */
/* ------------------------------------------------------------------------- */

static void json_print_string(FILE *f, const char *s)
{
    const unsigned char *p = (const unsigned char *)(s ? s : "");

    fputc('"', f);
    for (; *p; p++) {
        switch (*p) {
        case '"':
            fputs("\\\"", f);
            break;
        case '\\':
            fputs("\\\\", f);
            break;
        case '\b':
            fputs("\\b", f);
            break;
        case '\f':
            fputs("\\f", f);
            break;
        case '\n':
            fputs("\\n", f);
            break;
        case '\r':
            fputs("\\r", f);
            break;
        case '\t':
            fputs("\\t", f);
            break;
        default:
            if (*p < 0x20)
                fprintf(f, "\\u%04x", (unsigned)*p);
            else
                fputc(*p, f);
            break;
        }
    }
    fputc('"', f);
}

static const char *decision_name(int decision)
{
    switch (decision) {
    case WEFT_LOAD_DECISION_WRAPPED:
        return "wrapped";
    case WEFT_LOAD_DECISION_EMULATED:
        return "emulated";
    default:
        return "error";
    }
}

static void print_json(FILE *f, const char *root_path, const Analysis *a,
                       const EngineResult *eng, int ok)
{
    size_t i;

    fputs("{\n", f);
    fputs("  \"tool\": \"weft-check-deps\",\n", f);
    fputs("  \"library\": ", f);
    json_print_string(f, root_path);
    fputs(",\n", f);
    fprintf(f, "  \"ok\": %s,\n", ok ? "true" : "false");
    fputs("  \"policy\": ", f);
    json_print_string(f, a->nlibs ? decision_name(a->libs[0].decision)
                                  : "error");
    fputs(",\n", f);

    fputs("  \"libraries\": [\n", f);
    for (i = 0; i < a->nlibs; i++) {
        const LoadedLib *lib = &a->libs[i];
        fputs("    {\"path\": ", f);
        json_print_string(f, lib->path);
        fputs(", \"soname\": ", f);
        json_print_string(f, lib->soname);
        fputs(", \"policy\": ", f);
        json_print_string(f, decision_name(lib->decision));
        fprintf(f, ", \"root\": %s", lib->is_root ? "true" : "false");
        fputs(", \"needed\": [", f);
        {
            size_t j;
            for (j = 0; j < lib->info.nneeded; j++) {
                if (j)
                    fputs(", ", f);
                json_print_string(f, lib->info.needed[j]);
            }
        }
        fputs("]}", f);
        if (i + 1 < a->nlibs)
            fputc(',', f);
        fputc('\n', f);
    }
    fputs("  ],\n", f);

    fputs("  \"dependencies\": [\n", f);
    for (i = 0; i < a->nedges; i++) {
        const DepEdge *e = &a->edges[i];
        fputs("    {\"requester\": ", f);
        json_print_string(f, e->requester);
        fputs(", \"name\": ", f);
        json_print_string(f, e->name);
        fputs(", \"resolved\": ", f);
        json_print_string(f, e->resolved_ok ? (e->resolved ? e->resolved : "")
                                            : "");
        fputs(", \"policy\": ", f);
        json_print_string(f, decision_name(e->decision));
        fprintf(f, ", \"found\": %s}", e->resolved_ok ? "true" : "false");
        if (i + 1 < a->nedges)
            fputc(',', f);
        fputc('\n', f);
    }
    fputs("  ],\n", f);

    fputs("  \"unresolved_symbols\": [", f);
    for (i = 0; i < a->nmissing_syms; i++) {
        if (i)
            fputs(", ", f);
        fputs("{\"library\": ", f);
        json_print_string(f, a->missing_syms[i].library);
        fputs(", \"symbol\": ", f);
        json_print_string(f, a->missing_syms[i].symbol);
        fputc('}', f);
    }
    fputs("],\n", f);

    fputs("  \"missing_dependencies\": [", f);
    for (i = 0; i < a->nmissing_deps; i++) {
        if (i)
            fputs(", ", f);
        fputs("{\"requester\": ", f);
        json_print_string(f, a->missing_deps[i].requester);
        fputs(", \"dependency\": ", f);
        json_print_string(f, a->missing_deps[i].dep);
        fputc('}', f);
    }
    fputs("],\n", f);

    fputs("  \"engine\": {\"ran\": ", f);
    fputs(eng->ran ? "true" : "false", f);
    fprintf(f, ", \"ok\": %s, \"error\": ", eng->ok ? "true" : "false");
    if (eng->error[0])
        json_print_string(f, eng->error);
    else
        fputs("null", f);
    fputs("},\n", f);
    fprintf(f, "  \"result\": \"%s\"\n", ok ? "OK" : "FAILED");
    fputs("}\n", f);
}

static void print_human(FILE *f, const char *root_path, const Analysis *a,
                        const EngineResult *eng, int ok)
{
    size_t i, j;

    fprintf(f, "Weft dependency check: %s\n", root_path);
    fprintf(f, "Library: %s\n", a->nlibs ? a->libs[0].path : root_path);
    fprintf(f, "  Policy: %s\n",
            a->nlibs ? decision_name(a->libs[0].decision) : "error");

    fputs("NEEDED:\n", f);
    if (a->nlibs == 0 || a->libs[0].info.nneeded == 0) {
        fputs("  (none)\n", f);
    } else {
        for (i = 0; i < a->libs[0].info.nneeded; i++)
            fprintf(f, "  %s\n", a->libs[0].info.needed[i]);
    }

    fputs("Policy:\n", f);
    for (i = 0; i < a->nlibs; i++) {
        const LoadedLib *lib = &a->libs[i];
        fprintf(f, "  %s -> %s", lib->soname, decision_name(lib->decision));
        if (lib->allow_fallback)
            fputs(" (emulated fallback allowed)", f);
        if (lib->policy_error)
            fprintf(f, " [error: %s]", lib->policy_error);
        fprintf(f, " [%s]\n", lib->path);
    }

    fputs("Dependencies:\n", f);
    if (a->nedges == 0) {
        fputs("  (none)\n", f);
    } else {
        for (i = 0; i < a->nedges; i++) {
            const DepEdge *e = &a->edges[i];
            if (e->resolved_ok) {
                fprintf(f, "  %s -> %s [%s] (from %s)\n", e->name,
                        e->resolved ? e->resolved : "", decision_name(e->decision),
                        e->requester);
            } else {
                fprintf(f, "  %s -> <missing> (from %s)\n", e->name,
                        e->requester);
            }
        }
    }

    fputs("Unresolved symbols:\n", f);
    if (a->nmissing_syms == 0) {
        fputs("  (none)\n", f);
    } else {
        for (i = 0; i < a->nmissing_syms; i++) {
            fprintf(f, "  %s: %s\n", a->missing_syms[i].symbol,
                    a->missing_syms[i].library);
        }
    }

    fputs("Missing dependencies:\n", f);
    if (a->nmissing_deps == 0) {
        fputs("  (none)\n", f);
    } else {
        for (i = 0; i < a->nmissing_deps; i++) {
            fprintf(f, "  %s (required by %s)\n", a->missing_deps[i].dep,
                    a->missing_deps[i].requester);
        }
    }

    if (!eng->ran) {
        fprintf(f, "Engine verification: SKIPPED (%s)\n", eng->error);
    } else if (eng->ok) {
        fputs("Engine verification: OK\n", f);
    } else {
        fprintf(f, "Engine verification: FAILED (%s)\n", eng->error);
    }

    fprintf(f, "Result: %s (%zu missing dependenc%s, %zu unresolved symbol%s)\n",
            ok ? "OK" : "FAILED", a->nmissing_deps,
            a->nmissing_deps == 1 ? "y" : "ies", a->nmissing_syms,
            a->nmissing_syms == 1 ? "" : "s");
    (void)j;
}

/* ------------------------------------------------------------------------- */
/* Cleanup and main                                                          */
/* ------------------------------------------------------------------------- */

static void free_analysis(Analysis *a)
{
    size_t i;

    for (i = 0; i < a->nlibs; i++) {
        free(a->libs[i].path);
        free(a->libs[i].soname);
        free(a->libs[i].policy_error);
        free_elf_info(&a->libs[i].info);
    }
    free(a->libs);
    for (i = 0; i < a->nedges; i++) {
        free(a->edges[i].requester);
        free(a->edges[i].name);
        free(a->edges[i].resolved);
    }
    free(a->edges);
    for (i = 0; i < a->nmissing_deps; i++) {
        free(a->missing_deps[i].requester);
        free(a->missing_deps[i].dep);
    }
    free(a->missing_deps);
    for (i = 0; i < a->nmissing_syms; i++) {
        free(a->missing_syms[i].library);
        free(a->missing_syms[i].symbol);
    }
    free(a->missing_syms);
    memset(a, 0, sizeof(*a));
}

static void print_usage(FILE *f)
{
    fputs(
        "Usage: weft-check-deps <guest.so> [--library-paths <paths>] "
        "[--json]\n"
        "\n"
        "Check an x86_64 ELF shared library and its DT_NEEDED closure for "
        "missing\ndependencies and unresolved symbols, classify each library "
        "as wrapped or\nemulated with the Weft loader policy, and optionally "
        "verify loadability with\nlibweft-engine.so.\n"
        "\n"
        "Options:\n"
        "  --library-paths <paths>  Colon-separated guest library search "
        "directories\n"
        "                           (may contain $ORIGIN). Overrides no "
        "other paths; the\n"
        "                           requesting library's RPATH/RUNPATH and "
        "guest defaults\n"
        "                           are still searched. Never reads host "
        "LD_LIBRARY_PATH.\n"
        "  --json                   Emit machine-readable JSON to stdout\n"
        "  -h, --help               Show this help\n"
        "\n"
        "Environment:\n"
        "  WEFT_ENGINE_PATH         Explicit libweft-engine.so path\n"
        "  WEFT_BUILD_DIR           Build directory containing "
        "libweft-engine.so\n"
        "\n"
        "Exit status: 0 OK, 1 missing dependency/symbol or load failure, "
        "2 usage/input error.\n",
        f);
}

int main(int argc, char **argv)
{
    const char *guest = NULL;
    const char *library_paths = NULL;
    int json = 0;
    int i;
    char errbuf[512];
    uint8_t *root_buf = NULL;
    size_t root_len = 0;
    ElfInfo root_info;
    Analysis analysis;
    weft_loader_policy policy;
    EngineResult engine;
    int allow_fb;
    weft_load_decision root_decision;
    char *root_canon = NULL;
    int ok;
    int exit_code;
    size_t idx;

    memset(&root_info, 0, sizeof(root_info));
    memset(&analysis, 0, sizeof(analysis));
    memset(&policy, 0, sizeof(policy));
    memset(&engine, 0, sizeof(engine));

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(arg, "--json") == 0) {
            json = 1;
        } else if (strcmp(arg, "--library-paths") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr,
                        "weft-check-deps: --library-paths requires an "
                        "argument\n");
                print_usage(stderr);
                return 2;
            }
            library_paths = argv[++i];
        } else if (strncmp(arg, "--library-paths=", 16) == 0) {
            library_paths = arg + 16;
        } else if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "weft-check-deps: unknown option: %s\n", arg);
            print_usage(stderr);
            return 2;
        } else if (!guest) {
            guest = arg;
        } else {
            fprintf(stderr, "weft-check-deps: unexpected argument: %s\n",
                    arg);
            print_usage(stderr);
            return 2;
        }
    }

    if (!guest) {
        fprintf(stderr, "weft-check-deps: missing <guest.so>\n");
        print_usage(stderr);
        return 2;
    }

    if (!read_whole_file(guest, &root_buf, &root_len, errbuf,
                         sizeof(errbuf)) ||
        !parse_elf(root_buf, root_len, &root_info, errbuf, sizeof(errbuf))) {
        if (json) {
            fputs("{\n  \"tool\": \"weft-check-deps\",\n  \"ok\": false,\n"
                  "  \"library\": ",
                  stdout);
            json_print_string(stdout, guest);
            fputs(",\n  \"result\": \"FAILED\",\n  \"error\": ", stdout);
            json_print_string(stdout, errbuf);
            fputs("\n}\n", stdout);
        } else {
            fprintf(stderr, "weft-check-deps: %s: %s\n", guest, errbuf);
        }
        free(root_buf);
        free_elf_info(&root_info);
        return 2;
    }
    free(root_buf);
    root_buf = NULL;

    policy.library_paths = library_paths;
    {
        int prc = weft_loader_policy_init(&policy);
        if (prc != WEFT_OK) {
            fprintf(stderr,
                    "weft-check-deps: failed to initialize loader policy "
                    "(rc=%d)\n",
                    prc);
            free_elf_info(&root_info);
            return 2;
        }
    }

    root_canon = canonical_path_dup(guest);
    allow_fb = 0;
    root_decision = weft_loader_decide(&policy, root_canon, &allow_fb, errbuf,
                                       sizeof(errbuf));
    if (root_decision == WEFT_LOAD_DECISION_ERROR)
        analysis.policy_failed = 1;
    add_loaded_lib(&analysis, root_canon, &root_info, root_decision, allow_fb,
                   root_decision == WEFT_LOAD_DECISION_ERROR ? errbuf : NULL,
                   1);
    free(root_canon);

    /*
     * Walk the loaded-library work queue. New libraries appended during the
     * loop are processed in turn; cycles are cut by canonical path lookup.
     * Wrapped libraries are terminal: their own DT_NEEDED chain belongs to
     * the host loader, not the guest closure.
     */
    for (idx = 0; idx < analysis.nlibs; idx++) {
        LoadedLib *lib = &analysis.libs[idx];
        char *origin;
        size_t n;

        if (lib->decision == WEFT_LOAD_DECISION_WRAPPED)
            continue;
        if (lib->decision == WEFT_LOAD_DECISION_ERROR)
            continue;
        origin = path_dirname_dup(lib->path);
        /*
         * Keep a stable copy of the needed names: load_dependency may append
         * to analysis.libs and reallocate, invalidating lib.
         */
        n = lib->info.nneeded;
        for (i = 0; (size_t)i < n; i++) {
            char *needed = xstrdup(lib->info.needed[i]);
            char *requester = xstrdup(lib->path);
            char *parent_rpath = lib->info.rpath ? xstrdup(lib->info.rpath)
                                                 : NULL;
            char *parent_runpath =
                lib->info.runpath ? xstrdup(lib->info.runpath) : NULL;

            /* load_dependency reads parent fields; pass a temporary view. */
            {
                LoadedLib temp = *lib;
                temp.path = requester;
                temp.info.rpath = parent_rpath;
                temp.info.runpath = parent_runpath;
                load_dependency(&analysis, &policy, library_paths, &temp,
                                needed, origin);
            }
            free(needed);
            free(requester);
            free(parent_rpath);
            free(parent_runpath);
            lib = &analysis.libs[idx];
        }
        free(origin);
    }
    for (idx = 0; idx < analysis.nlibs; idx++) {
        if (analysis.libs[idx].decision == WEFT_LOAD_DECISION_ERROR)
            analysis.policy_failed = 1;
    }

    analyze_symbols(&analysis);
    {
        const char *engine_root = analysis.nlibs ? analysis.libs[0].path
                                                  : guest;
        run_engine_check(engine_root, library_paths, &analysis, &engine);
    }

    ok = (analysis.nmissing_deps == 0 && analysis.nmissing_syms == 0 &&
          !analysis.policy_failed && (!engine.ran || engine.ok));

    if (json)
        print_json(stdout, guest, &analysis, &engine, ok);
    else
        print_human(stdout, guest, &analysis, &engine, ok);

    exit_code = ok ? 0 : 1;
    free_analysis(&analysis);
    weft_loader_policy_free(&policy);
    return exit_code;
}
