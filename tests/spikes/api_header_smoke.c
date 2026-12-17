/* Public headers use siginfo_t/ucontext_t; callers under strict -std=c11
 * define the POSIX feature macro before their first system include. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "weft.h"
#include "weft_engine.h"

void weft_api_header_smoke(void)
{
    weft_ctx *(*volatile p_weft_load)(const weft_config *) = weft_load;
    int (*volatile p_weft_unload)(weft_ctx *) = weft_unload;
    void *(*volatile p_weft_dlopen)(weft_ctx *, const char *, int) = weft_dlopen;
    int (*volatile p_weft_dlclose)(weft_ctx *, void *) = weft_dlclose;
    void *(*volatile p_weft_dlsym)(weft_ctx *, void *, const char *) = weft_dlsym;
    void *(*volatile p_weft_dlsym_with_signature)(weft_ctx *, void *, const char *, const char *) =
        weft_dlsym_with_signature;
    void *(*volatile p_weft_method_stub)(weft_ctx *, const char *, const void *) = weft_method_stub;
    int (*volatile p_weft_dlinfo)(weft_ctx *, void *, int, void *) = weft_dlinfo;
    const char *(*volatile p_weft_dlerror)(weft_ctx *) = weft_dlerror;
    int (*volatile p_weft_register_hostfunc)(weft_ctx *, const void *, const char *, const char *) =
        weft_register_hostfunc;
    int (*volatile p_weft_register_hostfunc_with_callback)(weft_ctx *, const void *, const char *,
                                                           const char *, const void *, const char *) =
        weft_register_hostfunc_with_callback;
    int (*volatile p_weft_register_hostfunc_with_callback_arg)(weft_ctx *, const void *,
                                                               const char *, const char *,
                                                               const void *, const char *, int) =
        weft_register_hostfunc_with_callback_arg;
    int (*volatile p_weft_register_hostfunc_with_vaargs_policy)(weft_ctx *, const void *,
                                                                const char *, const char *,
                                                                weft_vaargs_policy, char, int) =
        weft_register_hostfunc_with_vaargs_policy;
    int (*volatile p_weft_register_hostdata)(weft_ctx *, const void *, const char *) =
        weft_register_hostdata;
    int (*volatile p_weft_unregister_hostfunc)(weft_ctx *, const void *, const char *) =
        weft_unregister_hostfunc;
    int (*volatile p_weft_handle_signal)(weft_ctx *, int, siginfo_t *, ucontext_t *) =
        weft_handle_signal;

    int (*volatile p_weft_engine_init)(const weft_engine_config *, weft_engine **) =
        weft_engine_init;
    void (*volatile p_weft_engine_cleanup)(weft_engine *) = weft_engine_cleanup;
    void *(*volatile p_weft_engine_dlopen)(weft_engine *, const char *, int) =
        weft_engine_dlopen;
    void *(*volatile p_weft_engine_dlsym)(weft_engine *, void *, const char *) =
        weft_engine_dlsym;
    int (*volatile p_weft_engine_dlclose)(weft_engine *, void *) = weft_engine_dlclose;
    int (*volatile p_weft_engine_dlinfo)(weft_engine *, void *, int, void *) =
        weft_engine_dlinfo;
    const char *(*volatile p_weft_engine_dlerror)(weft_engine *) = weft_engine_dlerror;
    int (*volatile p_weft_engine_call)(weft_engine *, void *, weft_guest_regs *) =
        weft_engine_call;
    void *(*volatile p_weft_engine_make_callback_bridge)(weft_engine *, const void *, const char *,
                                                         uint32_t) =
        weft_engine_make_callback_bridge;
    int (*volatile p_weft_engine_set_symbol_resolver)(weft_engine *, void *, void *) =
        weft_engine_set_symbol_resolver;
    int (*volatile p_weft_engine_handle_signal)(weft_engine *, int, siginfo_t *, ucontext_t *) =
        weft_engine_handle_signal;

    (void)p_weft_load;
    (void)p_weft_unload;
    (void)p_weft_dlopen;
    (void)p_weft_dlclose;
    (void)p_weft_dlsym;
    (void)p_weft_dlsym_with_signature;
    (void)p_weft_method_stub;
    (void)p_weft_dlinfo;
    (void)p_weft_dlerror;
    (void)p_weft_register_hostfunc;
    (void)p_weft_register_hostfunc_with_callback;
    (void)p_weft_register_hostfunc_with_callback_arg;
    (void)p_weft_register_hostfunc_with_vaargs_policy;
    (void)p_weft_register_hostdata;
    (void)p_weft_unregister_hostfunc;
    (void)p_weft_handle_signal;
    (void)p_weft_engine_init;
    (void)p_weft_engine_cleanup;
    (void)p_weft_engine_dlopen;
    (void)p_weft_engine_dlsym;
    (void)p_weft_engine_dlclose;
    (void)p_weft_engine_dlinfo;
    (void)p_weft_engine_dlerror;
    (void)p_weft_engine_call;
    (void)p_weft_engine_make_callback_bridge;
    (void)p_weft_engine_set_symbol_resolver;
    (void)p_weft_engine_handle_signal;
}
