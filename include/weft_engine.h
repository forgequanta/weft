#ifndef WEFT_ENGINE_H
#define WEFT_ENGINE_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <ucontext.h>

#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct weft_guest_regs {
    uint64_t rax, rbx, rcx, rdx, rsi, rdi, rbp, rsp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, rflags;
    uint64_t xmm[16][2]; /* [0]=低64位, [1]=高64位 */
} weft_guest_regs;

typedef struct weft_engine_config {
    const char   *library_paths;
    int           dynarec;
    int           trace;
    const char   *log_path;
    weft_exit_policy exit_policy;
    int           host_dispatch_signal;
    size_t        guest_stack_size;
} weft_engine_config;

WEFT_API int         weft_engine_init(const weft_engine_config *cfg, weft_engine **out);
WEFT_API void        weft_engine_cleanup(weft_engine *e);
WEFT_API void       *weft_engine_dlopen(weft_engine *e, const char *path, int mode);
WEFT_API void       *weft_engine_dlsym(weft_engine *e, void *handle, const char *name);
WEFT_API int         weft_engine_dlclose(weft_engine *e, void *handle);
WEFT_API int         weft_engine_dlinfo(weft_engine *e, void *handle, int req, void *arg);
WEFT_API const char *weft_engine_dlerror(weft_engine *e);
WEFT_API int         weft_engine_call(weft_engine *e, void *entry, weft_guest_regs *regs);
WEFT_API void       *weft_engine_make_callback_bridge(weft_engine *e, const void *host_entry,
                                                      const char *signature, uint32_t token);
WEFT_API int         weft_engine_set_symbol_resolver(weft_engine *e, void *fn, void *user);
WEFT_API int         weft_engine_handle_signal(weft_engine *e, int sig,
                                               siginfo_t *info, ucontext_t *uc);

/*
 * ELF symbol resolver hook (task 4.6).
 *
 * Pass a weft_engine_symbol_resolver_fn cast to void* to
 * weft_engine_set_symbol_resolver(e, (void*)fn, user); pass fn == NULL to
 * clear it (box64 default lookup remains unchanged when no resolver is set).
 *
 * The hook is consulted only for guest undefined/GOT/PLT relocations after
 * already-loaded guest libraries (global/preloaded/self) and before box64's
 * wrapped-native and emulated-library fallback. The requested `kind` is
 * WEFT_SYMBOL_KIND_FUNC for PLT/JUMP_SLOT/function symbols, DATA for
 * GLOB_DAT/object data relocations, or UNKNOWN for dlsym-like lookups.
 *
 * Return WEFT_OK (0) with a non-zero *out_addr when resolved (box64 applies an
 * existing alternate/bridge to function addresses; hostdata MUST only be
 * returned for DATA/UNKNOWN, never FUNC). WEFT_ERR_NOT_FOUND means "continue
 * box64 lookup"; any other negative status is a hard resolution failure whose
 * errbuf diagnostic is surfaced through loader dlerror, including the symbol
 * and requesting library name. Setting a resolver changes engine-global state
 * for the active engine context (single-instance contract).
 */
typedef enum {
    WEFT_SYMBOL_KIND_UNKNOWN = 0,
    WEFT_SYMBOL_KIND_FUNC = 1,
    WEFT_SYMBOL_KIND_DATA = 2
} weft_symbol_kind;

typedef int (*weft_engine_symbol_resolver_fn)(
    void *user,
    const char *name,
    const char *requester,
    weft_symbol_kind kind,
    uintptr_t *out_addr,
    uintptr_t *out_end,
    size_t *out_size,
    char *errbuf,
    size_t errlen);

/*
 * Generic callback bridge dispatcher hook (task 4.5).
 *
 * By default weft_engine_make_callback_bridge() only accepts signatures that
 * have a box64-generated scalar wrapper (e.g. iFi, iFii, dFd). Setting a
 * dispatcher lets Weft core (task 4.7) route arbitrary NBL signatures through
 * the generic 4.2/4.4 dispatcher:
 *   - the bridge wrapper captures the guest x86_64 registers (including rsp
 *     for direct stack access) and invokes `fn(user, host_entry, signature,
 *     token, in_regs, out_regs, x87_ret, out_flags, errbuf, errlen)`;
 *   - `out_regs` starts as a copy of `in_regs`; on WEFT_OK the engine writes
 *     rax/rdx/xmm0/xmm1 back to the guest. Set WEFT_ENGINE_CALLBACK_X87_RETURN
 *     in `*out_flags` when `x87_ret` holds an 80-bit x87 return value ('D' or
 *     x87-class aggregate), which the engine pushes onto the guest x87 stack;
 *   - returning a non-zero weft_status is a safe failure: return registers are
 *     zeroed, engine dlerror records the diagnostic, and no host call is made.
 * Pass fn == NULL to clear the dispatcher (scalar fallback remains active for
 * supported signatures). The hook is process-global engine state like the
 * rest of weft_engine_* and is exported only for the Weft core wiring.
 */
#define WEFT_ENGINE_CALLBACK_X87_RETURN 0x1u
typedef int (*weft_engine_callback_dispatch_fn)(
    void *user,
    const void *host_entry,
    const char *signature,
    uint32_t token,
    const weft_guest_regs *in_regs,
    weft_guest_regs *out_regs,
    unsigned char x87_ret[16],
    uint32_t *out_flags,
    char *errbuf,
    size_t errlen);

WEFT_API int         weft_engine_set_callback_dispatcher(
    weft_engine *e, weft_engine_callback_dispatch_fn fn, void *user);

/*
 * Mark a callback bridge tombstoned without freeing its box64 AddBridge brick
 * or alternate mapping (addAlternate has no delete; freeing would risk JIT
 * UAF). Subsequent calls through the old pointer fail safely/return 0 and set
 * weft_engine_dlerror. Re-registering the same host_entry + signature through
 * weft_engine_make_callback_bridge() reactivates the existing bridge with the
 * new token; a different signature for a tombstoned host_entry is rejected as
 * a conflict because the alternate target cannot be replaced.
 */
WEFT_API int         weft_engine_invalidate_callback_bridge(
    weft_engine *e, const void *host_entry, const char *signature);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_ENGINE_H */
