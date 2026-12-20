/*
 * compat/nbl_compat/nbl_compat.c -- optional NBL-style dispatch table backed
 * by libweft.so public API.  Independent module; never links libnbl.so.
 */
#define _GNU_SOURCE 1

#include "nbl_compat/nbl_compat.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "weft.h"

static _Thread_local char g_err[1024];
static _Thread_local int g_err_valid;

static weft_ctx *g_w;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_lib_paths[4096];

typedef struct compat_reg {
    struct compat_reg *next;
    const void *entry;
    char *name;
    char *sig;
} compat_reg;

static compat_reg *g_regs;

static void clear_error(void)
{
    g_err_valid = 0;
    g_err[0] = '\0';
}

static void set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof(g_err), fmt, ap);
    va_end(ap);
    g_err_valid = 1;
}

static void capture_weft_error(const char *op)
{
    const char *e = weft_dlerror(g_w);
    if (e != NULL && *e)
        set_error("%s: %s", op, e);
    else
        set_error("%s failed", op);
}

static const char *env_nonempty(const char *a, const char *b)
{
    const char *v = getenv(a);
    if (v && *v)
        return v;
    v = getenv(b);
    if (v && *v)
        return v;
    return NULL;
}

static int env_flag(const char *name)
{
    const char *v = getenv(name);
    return (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
}

static int valid_nonempty(const char *s)
{
    return s != NULL && s[0] != '\0';
}

static int record_registration(const void *entry, const char *name,
                               const char *sig)
{
    compat_reg *r;
    for (r = g_regs; r != NULL; r = r->next) {
        if (r->entry == entry && strcmp(r->name, name) == 0)
            return 0;
    }
    r = (compat_reg *)calloc(1, sizeof(*r));
    if (r == NULL)
        return -1;
    r->entry = entry;
    r->name = strdup(name);
    r->sig = sig ? strdup(sig) : NULL;
    if (r->name == NULL || (sig != NULL && r->sig == NULL)) {
        free(r->name);
        free(r->sig);
        free(r);
        return -1;
    }
    r->next = g_regs;
    g_regs = r;
    return 0;
}

/* ------------------------------------------------------------------ */
/* dispatch table                                                      */
/* ------------------------------------------------------------------ */

static void *compat_dlopen(const char *filename, int mode)
{
    void *h;
    clear_error();
    if (g_w == NULL) {
        set_error("dlopen: NBL compat layer is not loaded");
        return NULL;
    }
    h = weft_dlopen(g_w, filename, mode);
    if (h == NULL)
        capture_weft_error("dlopen");
    return h;
}

static int compat_dlclose(void *handle)
{
    int rc;
    clear_error();
    if (g_w == NULL) {
        set_error("dlclose: NBL compat layer is not loaded");
        return -1;
    }
    rc = weft_dlclose(g_w, handle);
    if (rc != WEFT_OK) {
        capture_weft_error("dlclose");
        return -1;
    }
    return 0;
}

static int compat_dlinfo(void *handle, int request, void *arg)
{
    int rc;
    clear_error();
    if (g_w == NULL) {
        set_error("dlinfo: NBL compat layer is not loaded");
        return -1;
    }
    rc = weft_dlinfo(g_w, handle, request, arg);
    if (rc != WEFT_OK) {
        capture_weft_error("dlinfo");
        return -1;
    }
    return 0;
}

static char *compat_dlerror(void)
{
    if (!g_err_valid)
        return NULL;
    g_err_valid = 0;
    return g_err;
}

static void *compat_dlsym(void *handle, const char *name)
{
    void *p;
    clear_error();
    if (g_w == NULL) {
        set_error("dlsym: NBL compat layer is not loaded");
        return NULL;
    }
    if (!valid_nonempty(name)) {
        set_error("dlsym: empty or NULL symbol name");
        return NULL;
    }
    p = weft_dlsym(g_w, handle, name);
    if (p == NULL)
        capture_weft_error("dlsym");
    return p;
}

static void *compat_dlsym_with_signature(void *handle, const char *name,
                                         const char *sig)
{
    void *p;
    clear_error();
    if (g_w == NULL) {
        set_error("dlsym_with_signature: NBL compat layer is not loaded");
        return NULL;
    }
    if (!valid_nonempty(name) || !valid_nonempty(sig)) {
        set_error("dlsym_with_signature: NULL/empty name or signature");
        return NULL;
    }
    p = weft_dlsym_with_signature(g_w, handle, name, sig);
    if (p == NULL)
        capture_weft_error("dlsym_with_signature");
    return p;
}

static int register_common_result(int rc, const void *entry, const char *name,
                                  const char *sig, const char *op)
{
    if (rc != WEFT_OK) {
        capture_weft_error(op);
        return 0;
    }
    if (record_registration(entry, name, sig) != 0) {
        /* Registration itself succeeded; failure to remember metadata is not
         * fatal for guest execution, but report it explicitly. */
        set_error("%s: out of memory recording registration", op);
        return 0;
    }
    return 1;
}

static bool compat_register_hostfunc(const void *entry, const char *name,
                                     const char *sig)
{
    int rc;
    clear_error();
    if (g_w == NULL) {
        set_error("register_hostfunc: NBL compat layer is not loaded");
        return false;
    }
    if (entry == NULL || !valid_nonempty(name) || !valid_nonempty(sig)) {
        set_error("register_hostfunc: NULL entry or empty name/signature");
        return false;
    }
    rc = weft_register_hostfunc(g_w, entry, name, sig);
    return register_common_result(rc, entry, name, sig,
                                  "register_hostfunc") != 0;
}

static bool compat_register_hostdata(const void *address, const char *name)
{
    int rc;
    clear_error();
    if (g_w == NULL) {
        set_error("register_hostdata: NBL compat layer is not loaded");
        return false;
    }
    if (address == NULL || !valid_nonempty(name)) {
        set_error("register_hostdata: NULL address or empty name");
        return false;
    }
    rc = weft_register_hostdata(g_w, address, name);
    if (rc != WEFT_OK) {
        capture_weft_error("register_hostdata");
        return false;
    }
    return true;
}

static bool check_callback_signature(const char *c_sig, const char *op)
{
    if (c_sig == NULL) {
        set_error("%s: NULL callback signature", op);
        return false;
    }
    /* NBL 0.8.53 only supports vFpp (vFppp is listed but broken). Enforce the
     * working form explicitly and fail gracefully instead of aborting. */
    if (strcmp(c_sig, "vFpp") != 0) {
        set_error("%s: unsupported callback signature '%s' (only vFpp is "
                  "supported)",
                  op, c_sig);
        return false;
    }
    return true;
}

static bool compat_register_hostfunc_with_callback(
    const void *entry, const char *name, const char *sig, const void *c_entry,
    const char *c_sig)
{
    int rc;
    clear_error();
    if (g_w == NULL) {
        set_error("register_hostfunc_with_callback: NBL compat layer is not "
                  "loaded");
        return false;
    }
    if (entry == NULL || !valid_nonempty(name) || !valid_nonempty(sig) ||
        c_entry == NULL) {
        set_error("register_hostfunc_with_callback: invalid argument");
        return false;
    }
    if (!check_callback_signature(c_sig, "register_hostfunc_with_callback"))
        return false;
    rc = weft_register_hostfunc_with_callback(g_w, entry, name, sig, c_entry,
                                              c_sig);
    return register_common_result(rc, entry, name, sig,
                                  "register_hostfunc_with_callback") != 0;
}

static bool compat_register_hostfunc_with_callback_arg(
    const void *entry, const char *name, const char *sig, const void *c_entry,
    const char *c_sig, int callback_arg_index)
{
    int rc;
    clear_error();
    if (g_w == NULL) {
        set_error("register_hostfunc_with_callback_arg: NBL compat layer is "
                  "not loaded");
        return false;
    }
    if (entry == NULL || !valid_nonempty(name) || !valid_nonempty(sig) ||
        c_entry == NULL || callback_arg_index < 0) {
        set_error("register_hostfunc_with_callback_arg: invalid argument");
        return false;
    }
    if (!check_callback_signature(c_sig,
                                  "register_hostfunc_with_callback_arg"))
        return false;
    rc = weft_register_hostfunc_with_callback_arg(
        g_w, entry, name, sig, c_entry, c_sig, callback_arg_index);
    return register_common_result(rc, entry, name, sig,
                                  "register_hostfunc_with_callback_arg") != 0;
}

static bool compat_register_hostfunc_with_vaargs_policy(
    const void *entry, const char *name, const char *sig,
    NblVaargsPolicy policy, char vaargs_type, bool include_terminator)
{
    int rc;
    clear_error();
    if (g_w == NULL) {
        set_error("register_hostfunc_with_vaargs_policy: NBL compat layer is "
                  "not loaded");
        return false;
    }
    if (entry == NULL || !valid_nonempty(name) || !valid_nonempty(sig)) {
        set_error("register_hostfunc_with_vaargs_policy: invalid argument");
        return false;
    }
    if (policy != NBL_VAARGS_NONE &&
        policy != NBL_VAARGS_NULL_TERMINATED) {
        set_error("register_hostfunc_with_vaargs_policy: unknown policy %d",
                  (int)policy);
        return false;
    }
    if (policy == NBL_VAARGS_NULL_TERMINATED && vaargs_type != 'p') {
        set_error("register_hostfunc_with_vaargs_policy: NULL_TERMINATED only "
                  "supports vaargs_type 'p' (got '%c')",
                  vaargs_type >= 32 && vaargs_type < 127 ? vaargs_type : '?');
        return false;
    }
    rc = weft_register_hostfunc_with_vaargs_policy(
        g_w, entry, name, sig, (weft_vaargs_policy)policy, vaargs_type,
        include_terminator ? 1 : 0);
    return register_common_result(rc, entry, name, sig,
                                  "register_hostfunc_with_vaargs_policy") != 0;
}

static bool compat_unregister_hostfunc(const void *entry, const char *name)
{
    compat_reg **pp;
    compat_reg *r = NULL;
    int rc;
    clear_error();
    if (g_w == NULL) {
        set_error("unregister_hostfunc: NBL compat layer is not loaded");
        return false;
    }
    if (entry == NULL) {
        set_error("unregister_hostfunc: NULL entry");
        return false;
    }
    for (pp = &g_regs; *pp != NULL; pp = &(*pp)->next) {
        if ((*pp)->entry == entry &&
            (name == NULL || (*pp)->name == NULL ||
             strcmp((*pp)->name, name) == 0)) {
            r = *pp;
            break;
        }
    }
    if (r == NULL) {
        set_error("unregister_hostfunc: entry not registered%s%s",
                  name ? " under name " : "", name ? name : "");
        return false;
    }
    rc = weft_unregister_hostfunc(g_w, entry, r->name);
    if (rc != WEFT_OK) {
        capture_weft_error("unregister_hostfunc");
        return false;
    }
    for (pp = &g_regs; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == r) {
            *pp = r->next;
            break;
        }
    }
    free(r->name);
    free(r->sig);
    free(r);
    return true;
}

static void *compat_method_stub(const char *sig, const void *entry)
{
    void *p;
    clear_error();
    if (g_w == NULL) {
        set_error("method_stub: NBL compat layer is not loaded");
        return NULL;
    }
    if (!valid_nonempty(sig) || entry == NULL) {
        set_error("method_stub: invalid signature or entry");
        return NULL;
    }
    p = weft_method_stub(g_w, sig, entry);
    if (p == NULL)
        capture_weft_error("method_stub");
    return p;
}

static bool compat_is_tr_handle(void *handle)
{
    return handle != NULL && handle != RTLD_DEFAULT && handle != RTLD_NEXT;
}

static bool compat_is_tr_symbol(const void *addr)
{
    (void)addr;
    return false;
}

static bool compat_is_tr_signal(const void *addr)
{
    (void)addr;
    return false;
}

static bool compat_tr_signalhandler(int sig, siginfo_t *info,
                                    ucontext_t *uc)
{
    int rc;
    if (g_w == NULL)
        return false;
    rc = weft_handle_signal(g_w, sig, info, uc);
    return rc == WEFT_SIGNAL_HANDLED;
}

static const void *compat_get_extension(uint32_t extension_id)
{
    (void)extension_id;
    return NULL;
}

static Nbl g_table = {
    .dlopen = compat_dlopen,
    .dlclose = compat_dlclose,
    .dlinfo = compat_dlinfo,
    .dlerror = compat_dlerror,
    .dlsym = compat_dlsym,
    .dlsym_with_signature = compat_dlsym_with_signature,
    .register_hostfunc = compat_register_hostfunc,
    .register_hostdata = compat_register_hostdata,
    .register_hostfunc_with_callback =
        compat_register_hostfunc_with_callback,
    .register_hostfunc_with_callback_arg =
        compat_register_hostfunc_with_callback_arg,
    .register_hostfunc_with_vaargs_policy =
        compat_register_hostfunc_with_vaargs_policy,
    .unregister_hostfunc = compat_unregister_hostfunc,
    .method_stub = compat_method_stub,
    .is_tr_handle = compat_is_tr_handle,
    .is_tr_symbol = compat_is_tr_symbol,
    .is_tr_signal = compat_is_tr_signal,
    .tr_signalhandler = compat_tr_signalhandler,
    .get_extension = compat_get_extension,
};

Nbl *nbl_load(int tr_mode, const char *nbl_lib_base,
              bool host_dispatch_signal)
{
    weft_config cfg;
    const char *env_paths;
    const char *env_dyn;

    (void)nbl_lib_base;
    clear_error();
    if (tr_mode != 1) {
        set_error("nbl_load: unsupported tr_mode %d (only 1 is supported)",
                  tr_mode);
        return NULL;
    }
    pthread_mutex_lock(&g_mu);
    if (g_w != NULL) {
        pthread_mutex_unlock(&g_mu);
        set_error("nbl_load: singleton compat layer is already loaded");
        return NULL;
    }
    env_paths = env_nonempty("WEFT_NBL_LIBRARY_PATH",
                             "NBL_GUEST_LIBRARY_PATH");
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    if (env_paths != NULL) {
        if (snprintf(g_lib_paths, sizeof(g_lib_paths), "%s", env_paths) <
            (int)sizeof(g_lib_paths))
            cfg.library_paths = g_lib_paths;
    }
    cfg.dynarec = -1;
    env_dyn = env_nonempty("WEFT_NBL_DYNAREC", "BE_NBL_DYNAREC");
    if (env_dyn != NULL) {
        if (strcmp(env_dyn, "0") == 0)
            cfg.dynarec = 0;
        else if (strcmp(env_dyn, "1") == 0)
            cfg.dynarec = 1;
        else {
            pthread_mutex_unlock(&g_mu);
            set_error("nbl_load: invalid dynarec env value '%s'", env_dyn);
            return NULL;
        }
    }
    cfg.trace = env_flag("WEFT_NBL_TRACE");
    cfg.exit_policy = WEFT_EXIT_LINUX;
    cfg.host_dispatch_signal = host_dispatch_signal ? 1 : 0;

    g_w = weft_load(&cfg);
    if (g_w == NULL) {
        const char *e = weft_dlerror(NULL);
        pthread_mutex_unlock(&g_mu);
        set_error("nbl_load: weft_load failed: %s", e ? e : "(no error)");
        return NULL;
    }
    g_regs = NULL;
    pthread_mutex_unlock(&g_mu);
    return &g_table;
}

void nbl_unload(Nbl *nbl)
{
    compat_reg *regs;
    weft_ctx *w;

    if (nbl != NULL && nbl != &g_table)
        return;
    pthread_mutex_lock(&g_mu);
    w = g_w;
    g_w = NULL;
    regs = g_regs;
    g_regs = NULL;
    pthread_mutex_unlock(&g_mu);
    if (w != NULL)
        (void)weft_unload(w);
    while (regs != NULL) {
        compat_reg *next = regs->next;
        free(regs->name);
        free(regs->sig);
        free(regs);
        regs = next;
    }
}

const char *weft_nbl_compat_last_error(void)
{
    if (!g_err_valid)
        return NULL;
    return g_err;
}
