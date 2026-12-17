#ifndef WEFT_H
#define WEFT_H

#include <signal.h>
#include <stddef.h>
#include <ucontext.h>

#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

WEFT_API weft_ctx   *weft_load(const weft_config *cfg);
WEFT_API int         weft_unload(weft_ctx *w);
WEFT_API void       *weft_dlopen(weft_ctx *w, const char *path, int flags);
WEFT_API int         weft_dlclose(weft_ctx *w, void *handle);
WEFT_API void       *weft_dlsym(weft_ctx *w, void *handle, const char *name);
WEFT_API void       *weft_dlsym_with_signature(weft_ctx *w, void *handle,
                                               const char *name, const char *signature);
WEFT_API void       *weft_method_stub(weft_ctx *w, const char *signature,
                                      const void *entry);
WEFT_API int         weft_dlinfo(weft_ctx *w, void *handle, int request, void *arg);
WEFT_API const char *weft_dlerror(weft_ctx *w);
WEFT_API int         weft_register_hostfunc(weft_ctx *w, const void *entry,
                                            const char *name, const char *signature);
WEFT_API int         weft_register_hostfunc_with_callback(weft_ctx *w,
                                                          const void *entry,
                                                          const char *name,
                                                          const char *signature,
                                                          const void *c_entry,
                                                          const char *c_signature);
WEFT_API int         weft_register_hostfunc_with_callback_arg(weft_ctx *w,
                                                              const void *entry,
                                                              const char *name,
                                                              const char *signature,
                                                              const void *c_entry,
                                                              const char *c_signature,
                                                              int callback_arg_index);
WEFT_API int         weft_register_hostfunc_with_vaargs_policy(weft_ctx *w,
                                                               const void *entry,
                                                               const char *name,
                                                               const char *signature,
                                                               weft_vaargs_policy policy,
                                                               char vaargs_type,
                                                               int include_terminator);
WEFT_API int         weft_register_hostdata(weft_ctx *w, const void *addr,
                                            const char *name);
WEFT_API int         weft_unregister_hostfunc(weft_ctx *w, const void *entry,
                                              const char *name);
WEFT_API int         weft_handle_signal(weft_ctx *w, int sig,
                                        siginfo_t *info, ucontext_t *uc);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_H */
