/*
 * Task 2.1 red probe for the D2 ABI handshake contract on the libweft side.
 *
 * Compiled and run at test time against the current headers and
 * build/libweft_core.a. It intentionally references weft_config.struct_size/
 * abi_version and weft_engine_config.struct_size/abi_version: before task 2.2
 * adds those tail fields this probe fails to compile, which is the required
 * compile-failure red evidence for design D2.
 *
 * All 13 engine entry points are defined as strong mock symbols so the future
 * centralized full-table engine bridge can resolve a complete engine table
 * without falling back to any special two-phase weak-symbol behavior.
 */
#define _GNU_SOURCE
#include "weft.h"
#include "weft_engine.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_mock_init_calls;
static int g_mock_cleanup_calls;
static int g_seen_ec_valid;
static size_t g_seen_ec_struct_size;
static uint64_t g_seen_ec_abi_version;
static int g_mock_token;
static int g_mock_handle;
static int g_mock_symbol;
static int g_mock_bridge;

int weft_engine_init(const weft_engine_config *cfg, weft_engine **out)
{
    g_mock_init_calls++;
    if (cfg != NULL) {
        g_seen_ec_valid = 1;
        g_seen_ec_struct_size = cfg->struct_size;
        g_seen_ec_abi_version = cfg->abi_version;
    }
    if (out != NULL)
        *out = (weft_engine *)(void *)&g_mock_token;
    return WEFT_OK;
}

void weft_engine_cleanup(weft_engine *e)
{
    (void)e;
    g_mock_cleanup_calls++;
}

void *weft_engine_dlopen(weft_engine *e, const char *path, int mode)
{
    (void)e;
    (void)path;
    (void)mode;
    return (void *)&g_mock_handle;
}

void *weft_engine_dlsym(weft_engine *e, void *handle, const char *name)
{
    (void)e;
    (void)handle;
    (void)name;
    return (void *)&g_mock_symbol;
}

int weft_engine_dlclose(weft_engine *e, void *handle)
{
    (void)e;
    (void)handle;
    return WEFT_OK;
}

int weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg)
{
    (void)e;
    (void)handle;
    (void)req;
    (void)arg;
    return WEFT_OK;
}

const char *weft_engine_dlerror(weft_engine *e)
{
    (void)e;
    return "mock probe engine error";
}

int weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs)
{
    (void)e;
    (void)entry;
    if (regs)
        regs->rax = 0;
    return WEFT_OK;
}

void *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                       const char *signature, uint32_t token)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    (void)token;
    return (void *)&g_mock_bridge;
}

int weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    return WEFT_OK;
}

int weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user)
{
    (void)e;
    (void)fn;
    (void)user;
    return WEFT_OK;
}

int weft_engine_invalidate_callback_bridge(weft_engine *e,
                                           const void *host_entry,
                                           const char *signature)
{
    (void)e;
    (void)host_entry;
    (void)signature;
    return WEFT_OK;
}

int weft_engine_handle_signal(weft_engine *e, int sig, siginfo_t *info,
                              ucontext_t *uc)
{
    (void)e;
    (void)sig;
    (void)info;
    (void)uc;
    return WEFT_SIGNAL_UNHANDLED;
}

static int failures;

static void fail(const char *msg)
{
    failures++;
    fprintf(stderr, "config_abi_probe FAIL: %s\n", msg);
}

static int error_is_readable(const char *err)
{
    if (err == NULL || err[0] == '\0')
        return 0;
    return strcasestr(err, "abi") != NULL ||
           strcasestr(err, "version") != NULL ||
           strcasestr(err, "struct") != NULL ||
           strcasestr(err, "size") != NULL ||
           strcasestr(err, "config") != NULL ||
           strcasestr(err, "handshake") != NULL;
}

static void init_default_cfg(weft_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->dynarec = -1;
    cfg->exit_policy = WEFT_EXIT_LINUX;
}

int main(int argc, char **argv)
{
    weft_config cfg;
    weft_ctx *w = NULL;
    const char *err = NULL;
    size_t ec_size = 0;
    uint64_t abi_ver = 0;

    /* 1. weft_load(NULL) must fill current default valid ABI fields and pass
     * them to the engine init hook. Capture the implementation's version so
     * the mismatch tests below do not hardcode a version number. */
    w = weft_load(NULL);
    if (w == NULL) {
        fail("weft_load(NULL) returned NULL with default config");
        return 1;
    }
    if (g_mock_init_calls != 1)
        fail("weft_load(NULL) did not call engine init exactly once");
    if (!g_seen_ec_valid)
        fail("engine init did not receive a non-NULL weft_engine_config");
    if (g_seen_ec_struct_size != sizeof(weft_engine_config)) {
        fprintf(stderr,
                "config_abi_probe FAIL: engine_config.struct_size=%zu, "
                "expected sizeof(weft_engine_config)=%zu\n",
                g_seen_ec_struct_size, sizeof(weft_engine_config));
        failures++;
    }
    if (g_seen_ec_abi_version == 0)
        fail("default engine_config.abi_version must be non-zero");
    ec_size = g_seen_ec_struct_size;
    abi_ver = g_seen_ec_abi_version;
    if (weft_unload(w) != WEFT_OK)
        fail("weft_unload after default load failed");
    if (g_mock_cleanup_calls != 1)
        fail("weft_unload did not call engine cleanup exactly once");

    /* Export the captured defaults so the real-engine probe can exercise a
     * valid engine config without hardcoding the version constant. */
    if (argc > 1 && argv[1] != NULL && argv[1][0] != '\0') {
        FILE *fp = fopen(argv[1], "w");
        if (fp == NULL) {
            fail("cannot write captured default engine config file");
        } else {
            fprintf(fp, "%zu %llu\n", ec_size,
                    (unsigned long long)abi_ver);
            fclose(fp);
        }
    }

    /* 2. Missing ABI handshake fields (zero-initialized old-style config) must
     * be rejected by libweft before calling engine init. */
    g_mock_init_calls = 0;
    init_default_cfg(&cfg);
    w = weft_load(&cfg);
    if (w != NULL) {
        fail("weft_load accepted config missing struct_size/abi_version");
        weft_unload(w);
    }
    if (g_mock_init_calls != 0)
        fail("engine init called for config missing ABI fields");
    err = weft_dlerror(NULL);
    if (!error_is_readable(err)) {
        fprintf(stderr,
                "config_abi_probe FAIL: missing-fields error not readable: %s\n",
                err ? err : "<null>");
        failures++;
    }

    /* 3. Different engine ABI version must be rejected. */
    g_mock_init_calls = 0;
    init_default_cfg(&cfg);
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = abi_ver ^ (uint64_t)0x5a5a5a5aU;
    if (cfg.abi_version == 0)
        cfg.abi_version = abi_ver + 1u;
    w = weft_load(&cfg);
    if (w != NULL) {
        fail("weft_load accepted mismatched abi_version");
        weft_unload(w);
    }
    if (g_mock_init_calls != 0)
        fail("engine init called for mismatched abi_version");
    err = weft_dlerror(NULL);
    if (!error_is_readable(err)) {
        fprintf(stderr,
                "config_abi_probe FAIL: version-mismatch error not readable: %s\n",
                err ? err : "<null>");
        failures++;
    }

    /* 4. Missing/invalid struct_size must be rejected (even with the correct
     * version), decoupling struct_size validation from version validation. */
    g_mock_init_calls = 0;
    init_default_cfg(&cfg);
    cfg.struct_size = 0;
    cfg.abi_version = abi_ver;
    w = weft_load(&cfg);
    if (w != NULL) {
        fail("weft_load accepted struct_size=0");
        weft_unload(w);
    }
    if (g_mock_init_calls != 0)
        fail("engine init called for struct_size=0");
    err = weft_dlerror(NULL);
    if (!error_is_readable(err)) {
        fprintf(stderr,
                "config_abi_probe FAIL: struct_size=0 error not readable: %s\n",
                err ? err : "<null>");
        failures++;
    }

    g_mock_init_calls = 0;
    init_default_cfg(&cfg);
    cfg.struct_size = sizeof(cfg) - 1;
    cfg.abi_version = abi_ver;
    w = weft_load(&cfg);
    if (w != NULL) {
        fail("weft_load accepted truncated struct_size=sizeof(cfg)-1");
        weft_unload(w);
    }
    if (g_mock_init_calls != 0)
        fail("engine init called for truncated struct_size");
    err = weft_dlerror(NULL);
    if (!error_is_readable(err)) {
        fprintf(stderr,
                "config_abi_probe FAIL: truncated struct_size error not "
                "readable: %s\n",
                err ? err : "<null>");
        failures++;
    }

    /* 5. Positive control: an explicit config with the captured valid
     * struct_size/abi_version must be accepted and forwarded intact. */
    g_mock_init_calls = 0;
    g_mock_cleanup_calls = 0;
    init_default_cfg(&cfg);
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = abi_ver;
    w = weft_load(&cfg);
    if (w == NULL) {
        err = weft_dlerror(NULL);
        fprintf(stderr,
                "config_abi_probe FAIL: explicit valid struct_size/abi_version "
                "rejected: %s\n",
                err ? err : "<no error>");
        failures++;
    } else {
        if (g_mock_init_calls != 1)
            fail("explicit valid config did not call engine init once");
        if (g_seen_ec_struct_size != sizeof(weft_engine_config))
            fail("explicit valid config did not forward engine struct_size");
        if (g_seen_ec_abi_version != abi_ver)
            fail("explicit valid config did not forward engine abi_version");
        if (weft_unload(w) != WEFT_OK)
            fail("explicit valid config unload failed");
        if (g_mock_cleanup_calls != 1)
            fail("explicit valid config did not call engine cleanup once");
    }

    /* 6. Engine config struct size expectation remains the current header size. */
    if (ec_size != sizeof(weft_engine_config)) {
        fail("engine config struct_size mismatch persisted");
    }

    return failures == 0 ? 0 : 1;
}
