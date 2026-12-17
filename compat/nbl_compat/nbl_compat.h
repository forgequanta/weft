/*
 * compat/nbl_compat/nbl_compat.h -- optional NBL-style dispatch-table
 * compatibility layer backed by libweft.so public API.
 *
 * This is an independent small module (not part of libweft.so's public API).
 * It defines a source-compatible Nbl dispatch table and nbl_load/nbl_unload
 * for hosts that call NBL APIs directly.  Build it as a separate shared
 * library or link it into a test host; do not mix it with libnbl.so.
 *
 * Differences from NBL 0.8.53:
 *   - errors return false/NULL with weft_nbl_compat_last_error() text instead
 *     of guarantee-failed abort;
 *   - singleton instance (NBL's table has no instance handle parameter);
 *   - c_signature for variadic callbacks is enforced as "vFpp";
 *   - NULL_TERMINATED policy only accepts vaargs_type 'p'.
 */
#ifndef WEFT_NBL_COMPAT_H
#define WEFT_NBL_COMPAT_H

#include <dlfcn.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <ucontext.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NBL_VAARGS_NONE = 0,
    NBL_VAARGS_NULL_TERMINATED = 1
} NblVaargsPolicy;

/* Layout mirrors Nbl from NBL 0.8.53 include/nbl.h (function-pointer order
 * is ABI-significant for callers using the original header at compile time). */
typedef struct {
    void *(*dlopen)(const char *filename, int mode);
    int (*dlclose)(void *handle);
    int (*dlinfo)(void *handle, int request, void *arg);
    char *(*dlerror)(void);
    void *(*dlsym)(void *handle, const char *name);
    void *(*dlsym_with_signature)(void *handle, const char *name,
                                  const char *nbl_signature);
    bool (*register_hostfunc)(const void *entry, const char *name,
                              const char *nbl_signature);
    bool (*register_hostdata)(const void *address, const char *name);
    bool (*register_hostfunc_with_callback)(const void *entry,
                                            const char *name,
                                            const char *nbl_signature,
                                            const void *c_entry,
                                            const char *c_signature);
    bool (*register_hostfunc_with_callback_arg)(const void *entry,
                                                const char *name,
                                                const char *nbl_signature,
                                                const void *c_entry,
                                                const char *c_signature,
                                                int callback_arg_index);
    bool (*register_hostfunc_with_vaargs_policy)(
        const void *entry, const char *name, const char *nbl_signature,
        NblVaargsPolicy policy, char vaargs_type, bool include_terminator);
    bool (*unregister_hostfunc)(const void *entry, const char *name);
    void *(*method_stub)(const char *nbl_signature, const void *entry);
    bool (*is_tr_handle)(void *handle);
    bool (*is_tr_symbol)(const void *addr);
    bool (*is_tr_signal)(const void *addr);
    bool (*tr_signalhandler)(int sig, siginfo_t *info, ucontext_t *uc);
    const void *(*get_extension)(uint32_t extension_id);
} Nbl;

/* Create/destroy the singleton Nbl table.  tr_mode 1 is accepted; the Weft
 * backend does not use nbl_lib_base.  Returns NULL on failure with an error
 * string available from weft_nbl_compat_last_error(). */
Nbl *nbl_load(int tr_mode, const char *nbl_lib_base,
              bool host_dispatch_signal);
void nbl_unload(Nbl *nbl);

/* Most recent compat-layer error text for the calling thread, or NULL. */
const char *weft_nbl_compat_last_error(void);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_NBL_COMPAT_H */
