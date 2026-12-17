#!/usr/bin/env bash
# Task 2.3 spike: verify weft engine configuration isolation, logging, error
# reporting/TLS isolation, explicit library paths, dynarec modes and exports.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

BOX64_BUILD="$ROOT/build/box64"
ENGINE="$ROOT/build/libweft-engine.so"
OUT="$ROOT/build/spikes/config_env"
REAL="$OUT/real"
DECOY="$OUT/decoy"
EMPTY="$OUT/empty"
mkdir -p "$OUT" "$REAL" "$DECOY" "$EMPTY"

echo "== [1/6] configure/build weft-engine =="
cmake -S third_party/box64 -B build/box64 \
    -DLIBBOX64=ON \
    -DWEFT_ENGINE=ON \
    -DLARCH64=ON \
    -DLARCH64_DYNAREC=ON \
    -DNOBOX64=ON \
    -DNOGIT=ON >/dev/null
cmake --build build/box64 --target weft-engine -j"$(nproc)"
if [ ! -s "$ENGINE" ]; then
    echo "[FAIL] $ENGINE was not produced" >&2
    exit 1
fi
echo "[ok] $ENGINE"

echo
echo "== [2/6] export / dependency check =="
NM_ALL="$(nm -D --defined-only "$ENGINE")"
printf '%s\n' "$NM_ALL" | sed 's/^/  dynsym: /'
GLOBAL_SYMS="$(printf '%s\n' "$NM_ALL" | awk '$2 ~ /^[A-Z]/ {print $3}' | grep -v '^$' || true)"
LOCAL_SYMS="$(printf '%s\n' "$NM_ALL" | awk '$2 ~ /^[a-z]/ {print $3}' | grep -v '^$' || true)"
BAD_GLOBAL="$(printf '%s\n' "$GLOBAL_SYMS" | grep -v '^weft_engine_' || true)"
if [ -n "$LOCAL_SYMS" ]; then
    echo "[info] local non-exported .dynsym glue: $(printf '%s' "$LOCAL_SYMS" | tr '\n' ' ')"
fi
NON_WEFT_BAD="$(readelf --dyn-syms -W "$ENGINE" | awk '
    $1 ~ /^[0-9]+:$/ && $7 != "UND" && $8 != "" &&
    $8 !~ /^weft_engine_/ && $5 != "LOCAL" {print $5, $8}
' || true)"
if [ -n "$BAD_GLOBAL" ] || [ -n "$NON_WEFT_BAD" ]; then
    echo "[FAIL] unexpected exported dynamic symbol(s):" >&2
    printf '%s\n' "$BAD_GLOBAL" "$NON_WEFT_BAD" >&2
    exit 1
fi
echo "[PASS] dynamic exports are weft_engine_* only"

LDD_OUT="$(ldd "$ENGINE")"
printf '%s\n' "$LDD_OUT" | sed 's/^/  /'
if printf '%s\n' "$LDD_OUT" | grep -E 'libbox64|libnbl|libbox64-shared' >/dev/null; then
    echo "[FAIL] forbidden dependency in libweft-engine.so" >&2
    exit 1
fi
echo "[PASS] no libbox64/libnbl dependency"

echo
echo "== [3/6] build guest libraries and test harness =="
cat > "$OUT/guest_real.c" <<'EOF'
int answer(void) { return 41; }
int add(int a, int b) { return a + b; }
EOF
cat > "$OUT/guest_decoy.c" <<'EOF'
int answer(void) { return 999; }
int add(int a, int b) { return -1; }
EOF
zig cc -target x86_64-linux-gnu -shared -fPIC -O2 \
    -o "$REAL/libcfg_guest.so" "$OUT/guest_real.c"
zig cc -target x86_64-linux-gnu -shared -fPIC -O2 \
    -o "$DECOY/libcfg_guest.so" "$OUT/guest_decoy.c"

cat > "$OUT/config_env_test.c" <<'EOF'
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weft_engine.h"

extern char **environ;

static int failures = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (cond)                                                             \
            printf("[PASS] %s\n", (msg));                                     \
        else {                                                                \
            printf("[FAIL] %s\n", (msg));                                     \
            ++failures;                                                       \
        }                                                                     \
    } while (0)

typedef struct {
    char **items;
    size_t n;
} env_snapshot_t;

static void env_snapshot(env_snapshot_t *s)
{
    s->n = 0;
    while (environ && environ[s->n])
        ++s->n;
    s->items = (char **)calloc(s->n ? s->n : 1, sizeof(char *));
    for (size_t i = 0; i < s->n; ++i)
        s->items[i] = strdup(environ[i]);
}

static void env_free(env_snapshot_t *s)
{
    for (size_t i = 0; i < s->n; ++i)
        free(s->items[i]);
    free(s->items);
    memset(s, 0, sizeof(*s));
}

static int env_equal(const env_snapshot_t *s, const char *where)
{
    size_t cur = 0;
    while (environ && environ[cur])
        ++cur;
    if (cur != s->n) {
        printf("  env count changed at %s: %zu -> %zu\n", where, s->n, cur);
        return 0;
    }
    for (size_t i = 0; i < s->n; ++i) {
        int found = 0;
        for (size_t j = 0; j < cur; ++j) {
            if (strcmp(s->items[i], environ[j]) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) {
            printf("  env entry changed at %s: %s\n", where, s->items[i]);
            return 0;
        }
    }
    return 1;
}

static void pollute_process_env(void)
{
    /* LD_PRELOAD is already processed by the host loader; changing it now
     * exercises the env snapshot without affecting this process's startup. */
    setenv("LD_PRELOAD", "/tmp/weft-fake-preload-sentinel.so", 1);
    setenv("BOX64_WEFT_TEST_SENTINEL", "keep-me", 1);
}

static int cycle_call(weft_engine *e, const char *guest_name, int dynarec,
                      const char *label)
{
    char msg[256];
    void *h = weft_engine_dlopen(e, guest_name, RTLD_NOW | RTLD_GLOBAL);
    snprintf(msg, sizeof(msg), "%s: dlopen(%s) succeeded", label, guest_name);
    CHECK(h != NULL, msg);
    if (!h) {
        printf("  dlerror: %s\n", weft_engine_dlerror(e));
        return 1;
    }
    void *answer = weft_engine_dlsym(e, h, "answer");
    void *add = weft_engine_dlsym(e, h, "add");
    snprintf(msg, sizeof(msg), "%s: dlsym(answer/add) succeeded", label);
    CHECK(answer != NULL && add != NULL, msg);
    if (!answer || !add) {
        printf("  dlerror: %s\n", weft_engine_dlerror(e));
        weft_engine_dlclose(e, h);
        return 1;
    }

    weft_guest_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.rflags = 0x202;
    int rc = weft_engine_call(e, answer, &regs);
    snprintf(msg, sizeof(msg), "%s: guest answer() == 41 (dynarec=%d)",
             label, dynarec);
    CHECK(rc == WEFT_OK && (int)regs.rax == 41, msg);

    memset(&regs, 0, sizeof(regs));
    regs.rdi = 3;
    regs.rsi = 4;
    regs.rflags = 0x202;
    rc = weft_engine_call(e, add, &regs);
    snprintf(msg, sizeof(msg), "%s: guest add(3,4) == 7", label);
    CHECK(rc == WEFT_OK && (int)regs.rax == 7, msg);

    rc = weft_engine_dlclose(e, h);
    snprintf(msg, sizeof(msg), "%s: dlclose succeeded", label);
    CHECK(rc == WEFT_OK, msg);
    return 0;
}

typedef struct {
    weft_engine *e;
    void *handle;
    int id;
    char name[64];
    int ok;
} tls_arg_t;

static void *tls_worker(void *p)
{
    tls_arg_t *a = (tls_arg_t *)p;
    snprintf(a->name, sizeof(a->name), "missing_thread_symbol_%d", a->id);
    void *sym = weft_engine_dlsym(a->e, a->handle, a->name);
    if (sym != NULL)
        return NULL;
    const char *err = weft_engine_dlerror(a->e);
    a->ok = err && strstr(err, a->name) != NULL;
    return NULL;
}

static int mode_full(const char *lib_paths, const char *guest_name,
                     const char *bad_log)
{
    env_snapshot_t snap;
    pollute_process_env();
    env_snapshot(&snap);

    /* Invalid configs: must fail without partial initialization and without
     * touching the environment. */
    struct {
        const char *name;
        weft_engine_config cfg;
    } invalid[] = {
        {"dynarec=2", {0}},
        {"dynarec=-2", {0}},
        {"trace=2", {0}},
        {"exit_policy=99", {0}},
        {"host_dispatch_signal=2", {0}},
        {"guest_stack_size=1", {0}},
        {"guest_stack_size=1GiB+1", {0}},
    };
    invalid[0].cfg.dynarec = 2;
    invalid[1].cfg.dynarec = -2;
    invalid[2].cfg.trace = 2;
    invalid[3].cfg.exit_policy = (weft_exit_policy)99;
    invalid[4].cfg.host_dispatch_signal = 2;
    invalid[5].cfg.guest_stack_size = 1;
    invalid[6].cfg.guest_stack_size = (size_t)1024 * 1024 * 1024 + 1;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        weft_engine *e = (weft_engine *)0x1;
        int rc = weft_engine_init(&invalid[i].cfg, &e);
        char msg[160];
        snprintf(msg, sizeof(msg), "invalid config %s rejected", invalid[i].name);
        CHECK(rc != WEFT_OK && e == NULL, msg);
        msg[0] = '\0';
        snprintf(msg, sizeof(msg), "invalid config %s has readable error",
                 invalid[i].name);
        CHECK(weft_engine_dlerror(NULL)[0] != '\0', msg);
        CHECK(env_equal(&snap, invalid[i].name), "env unchanged after invalid config");
    }

    {
        int rc = weft_engine_init(NULL, NULL);
        CHECK(rc == WEFT_ERR_INVALID && weft_engine_dlerror(NULL)[0] != '\0',
              "weft_engine_init(NULL out) returns invalid with TLS error");
    }

    /* log_path open failure. */
    {
        weft_engine_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.dynarec = 0;
        cfg.log_path = bad_log;
        cfg.library_paths = lib_paths;
        weft_engine *e = NULL;
        int rc = weft_engine_init(&cfg, &e);
        CHECK(rc == WEFT_ERR_IO && e == NULL,
              "unopenable log_path returns WEFT_ERR_IO");
        CHECK(strstr(weft_engine_dlerror(NULL), bad_log) != NULL,
              "log_path failure error mentions path");
        CHECK(env_equal(&snap, "log_path failure"),
              "env unchanged after log_path failure");
    }

    /* Default config init/cleanup. */
    {
        weft_engine *e = NULL;
        int rc = weft_engine_init(NULL, &e);
        CHECK(rc == WEFT_OK && e != NULL, "cfg==NULL default init succeeded");
        if (e) {
            CHECK(env_equal(&snap, "default init"), "env unchanged after default init");
            weft_engine_cleanup(e);
        }
        CHECK(env_equal(&snap, "default cleanup"),
              "env unchanged after default cleanup");
    }

    /* Explicit library_paths with polluted LD_LIBRARY_PATH etc: must load real
     * guest (answer 41), not decoy (999). Test dynarec=0 and dynarec=1 and a
     * non-default guest_stack_size. */
    for (int dyn = 0; dyn <= 1; ++dyn) {
        weft_engine_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.library_paths = lib_paths;
        cfg.dynarec = dyn;
        cfg.trace = 0;
        cfg.exit_policy = WEFT_EXIT_LINUX;
        cfg.guest_stack_size = 128u * 1024u;
        weft_engine *e = NULL;
        int rc = weft_engine_init(&cfg, &e);
        char msg[160];
        snprintf(msg, sizeof(msg), "explicit-path init (dynarec=%d)", dyn);
        CHECK(rc == WEFT_OK && e != NULL, msg);
        if (rc != WEFT_OK || !e) {
            printf("  dlerror: %s\n", weft_engine_dlerror(NULL));
            continue;
        }
        CHECK(env_equal(&snap, "explicit init"), "env unchanged after explicit init");

        char label[64];
        snprintf(label, sizeof(label), "dynarec=%d", dyn);
        cycle_call(e, guest_name, dyn, label);

        /* Error paths include names/handles. */
        void *missing = weft_engine_dlsym(e, (void *)0x1234,
                                          "no_such_symbol_weft");
        CHECK(missing == NULL &&
                  strstr(weft_engine_dlerror(e), "no_such_symbol_weft") != NULL,
              "dlsym missing symbol error mentions symbol name");
        int info_rc = weft_engine_dlinfo(e, (void *)0x1234, 12345, &rc);
        CHECK(info_rc == WEFT_ERR_UNSUPPORTED &&
                  strstr(weft_engine_dlerror(e), "12345") != NULL,
              "dlinfo unknown request returns UNSUPPORTED with request in error");

        /* Open real guest handle for handle and TLS tests. */
        void *h = weft_engine_dlopen(e, guest_name, RTLD_NOW | RTLD_GLOBAL);
        CHECK(h != NULL, "dlopen for handle/TLS tests succeeded");
        if (h) {
            struct link_map *lm = NULL;
            int drc = weft_engine_dlinfo(e, h, RTLD_DI_LINKMAP, &lm);
            CHECK(drc == WEFT_OK && lm != NULL &&
                      weft_engine_dlerror(e)[0] == '\0',
                  "dlinfo LINKMAP succeeded and cleared error");

            /* Main thread sets an error, worker threads set their own errors. */
            void *main_missing = weft_engine_dlsym(
                e, h, "main_thread_missing_symbol");
            const char *main_err = weft_engine_dlerror(e);
            CHECK(main_missing == NULL &&
                      strstr(main_err, "main_thread_missing_symbol") != NULL,
                  "main thread dlsym error readable");

            tls_arg_t args[4];
            pthread_t tids[4];
            for (int i = 0; i < 4; ++i) {
                memset(&args[i], 0, sizeof(args[i]));
                args[i].e = e;
                args[i].handle = h;
                args[i].id = i;
            }
            for (int i = 0; i < 4; ++i)
                pthread_create(&tids[i], NULL, tls_worker, &args[i]);
            for (int i = 0; i < 4; ++i)
                pthread_join(tids[i], NULL);
            int all_ok = 1;
            for (int i = 0; i < 4; ++i)
                if (!args[i].ok)
                    all_ok = 0;
            CHECK(all_ok, "worker threads have isolated TLS error messages");
            CHECK(strstr(weft_engine_dlerror(e), "main_thread_missing_symbol") !=
                      NULL,
                  "main thread TLS error unaffected by worker threads");

            /* Unknown handle errors. */
            int crc = weft_engine_dlclose(e, (void *)0xdeadbeef);
            CHECK(crc != WEFT_OK && weft_engine_dlerror(e)[0] != '\0',
                  "dlclose unknown handle returns error");
            int irc = weft_engine_dlinfo(e, (void *)0xdeadbeef,
                                         RTLD_DI_LINKMAP, &lm);
            CHECK(irc != WEFT_OK && weft_engine_dlerror(e)[0] != '\0',
                  "dlinfo unknown handle returns error");

            int close_rc = weft_engine_dlclose(e, h);
            CHECK(close_rc == WEFT_OK, "dlclose real handle succeeded");
            int closed_rc = weft_engine_dlinfo(e, h, RTLD_DI_LINKMAP, &lm);
            CHECK(closed_rc != WEFT_OK && weft_engine_dlerror(e)[0] != '\0',
                  "dlinfo closed handle returns error");
        }

        CHECK(env_equal(&snap, "pre-cleanup"), "env unchanged after guest calls");
        weft_engine_cleanup(e);
        CHECK(env_equal(&snap, "post-cleanup"), "env unchanged after cleanup");
    }

    env_free(&snap);
    return failures;
}

static int mode_log(const char *lib_paths, const char *guest_name,
                    const char *log_path, int dynarec, int trace)
{
    env_snapshot_t snap;
    pollute_process_env();
    env_snapshot(&snap);

    weft_engine_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.library_paths = lib_paths;
    cfg.dynarec = dynarec;
    cfg.trace = trace;
    cfg.log_path = log_path;
    weft_engine *e = NULL;
    int rc = weft_engine_init(&cfg, &e);
    CHECK(rc == WEFT_OK && e != NULL, "log-mode init succeeded");
    if (rc != WEFT_OK || !e) {
        printf("  dlerror: %s\n", weft_engine_dlerror(NULL));
        env_free(&snap);
        return failures;
    }
    cycle_call(e, guest_name, dynarec, "log-mode");
    weft_engine_cleanup(e);
    CHECK(env_equal(&snap, "log-mode"),
          "env unchanged across log-mode init/cleanup");
    env_free(&snap);
    return failures;
}

static int mode_stderr(const char *lib_paths, const char *guest_name, int dynarec)
{
    weft_engine_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.library_paths = lib_paths;
    cfg.dynarec = dynarec;
    cfg.trace = 1;
    cfg.log_path = NULL;
    weft_engine *e = NULL;
    int rc = weft_engine_init(&cfg, &e);
    CHECK(rc == WEFT_OK && e != NULL, "stderr-log init succeeded");
    if (rc == WEFT_OK && e) {
        cycle_call(e, guest_name, dynarec, "stderr-log");
        weft_engine_cleanup(e);
    }
    return failures;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s full <lib_paths> <guest> <badlog>\n"
                        "       %s log <lib_paths> <guest> <logpath> <dynarec> <trace>\n"
                        "       %s stderr <lib_paths> <guest> <dynarec>\n",
                argv[0], argv[0], argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "full") == 0 && argc == 5)
        mode_full(argv[2], argv[3], argv[4]);
    else if (strcmp(argv[1], "log") == 0 && argc == 7)
        mode_log(argv[2], argv[3], argv[4], atoi(argv[5]), atoi(argv[6]));
    else if (strcmp(argv[1], "stderr") == 0 && argc == 5)
        mode_stderr(argv[2], argv[3], atoi(argv[4]));
    else {
        fprintf(stderr, "bad arguments\n");
        return 2;
    }
    printf("config_env_test: %s (%d failure(s))\n",
           failures ? "FAIL" : "ALL PASS", failures);
    return failures ? 1 : 0;
}
EOF

gcc -std=c11 -O2 -Wall -Wextra -I"$ROOT/include" \
    -o "$OUT/config_env_test" "$OUT/config_env_test.c" \
    -L"$ROOT/build" -lweft-engine -Wl,-rpath,"$ROOT/build" \
    -ldl -lpthread

echo
echo "== [4/6] config isolation / errors / TLS / dynarec =="
# Polluted host environment: engine must ignore it for config/paths and keep
# every variable byte-for-byte intact across init/cleanup.
run_polluted() {
    env \
        LD_LIBRARY_PATH="$DECOY" \
        LD_PRELOAD= \
        BOX64_LOG=3 \
        BOX64_DYNAREC=0 \
        BOX64_LD_LIBRARY_PATH="$DECOY" \
        BOX64_TRACE=1 \
        BOX64_SYSINFO_CACHED=1 \
        BOX64_SYSINFO_NCPU=1 \
        BOX64_SYSINFO_CPUNAME="polluted-cpu" \
        "$@"
}
run_polluted "$OUT/config_env_test" full \
    "$EMPTY:$REAL" "libcfg_guest.so" "$OUT/no_such_dir/engine.log"

echo
echo "== [5/6] trace / log_path / stderr =="
LOG_D0="$OUT/trace_dynarec0.log"
LOG_D1="$OUT/trace_dynarec1.log"
LOG_D0_OFF="$OUT/trace_off.log"
STDERR_LOG="$OUT/stderr_trace.log"
rm -f "$LOG_D0" "$LOG_D1" "$LOG_D0_OFF" "$STDERR_LOG"
run_polluted "$OUT/config_env_test" log \
    "$EMPTY:$REAL" "libcfg_guest.so" "$LOG_D0" 0 1
run_polluted "$OUT/config_env_test" log \
    "$EMPTY:$REAL" "libcfg_guest.so" "$LOG_D1" 1 1
run_polluted "$OUT/config_env_test" log \
    "$EMPTY:$REAL" "libcfg_guest.so" "$LOG_D0_OFF" 1 0
run_polluted "$OUT/config_env_test" stderr \
    "$EMPTY:$REAL" "libcfg_guest.so" 1 2>"$STDERR_LOG"

if [ ! -s "$LOG_D0" ] || ! grep -q "weft-engine: dynarec=0" "$LOG_D0"; then
    echo "[FAIL] trace=1 dynarec=0 log missing expected content" >&2
    cat "$LOG_D0" >&2 || true
    exit 1
fi
if [ ! -s "$LOG_D1" ] || ! grep -q "weft-engine: dynarec=1" "$LOG_D1"; then
    echo "[FAIL] trace=1 dynarec=1 log missing expected content" >&2
    cat "$LOG_D1" >&2 || true
    exit 1
fi
echo "[PASS] trace=1 log_path captured dynarec=0/1 engine logs"
if grep -q "weft-engine:" "$LOG_D0_OFF"; then
    echo "[FAIL] trace=0 still emitted engine info logs" >&2
    exit 1
fi
echo "[PASS] trace=0 suppresses engine info logs"
if [ ! -s "$STDERR_LOG" ] || ! grep -q "weft-engine: dynarec=1" "$STDERR_LOG"; then
    echo "[FAIL] default stderr logging with trace=1 missing content" >&2
    cat "$STDERR_LOG" >&2 || true
    exit 1
fi
echo "[PASS] trace=1 without log_path writes to stderr"

echo
echo "== [6/6] summary =="
echo "config_env: PASS"
