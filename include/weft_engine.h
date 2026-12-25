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
    /* Task 4.6: exact stack-argument payload prepared by host stubs. The
     * buffer starts at caller RSP (callee [rsp+8]) and is copied by the engine
     * onto the guarded per-thread guest stack; when non-NULL (or length > 0)
     * the engine ignores regs->rsp for frame placement. Legacy direct callers
     * leaving these zero keep regs->rsp semantics; an rsp outside the guest
     * stack without stack_args is rejected instead of executing unguarded. */
    const void *stack_args;
    size_t stack_args_len;
    /* Optional guest stack bounds filled by the engine on callback dispatch so
     * bridge frames can enforce direct-path A-tail/stack bounds. */
    uint64_t guest_stack_lo;
    uint64_t guest_stack_hi;
    /* Reserved for task 4.8: optional output buffer receiving raw x87 return
     * bytes (16-byte extended, first 10 meaningful). NULL means unused. */
    unsigned char *x87_ret;
} weft_guest_regs;

typedef enum {
    WEFT_ENGINE_LIBRARY_ERROR = -1,
    WEFT_ENGINE_LIBRARY_EMULATED = 0,
    WEFT_ENGINE_LIBRARY_WRAPPED = 1
} weft_engine_library_decision;

/* Optional library classification hook (task 5.3). The embedded Weft core
 * installs its loader policy here; library.c calls it from NewLibrary for
 * every loaded library and loads either wrapped or emulated accordingly.
 * Returning ERROR fails the load without a silent category fallback. A NULL
 * hook selects the engine's built-in default classification. */
typedef int (*weft_engine_library_policy_fn)(void *user, const char *path,
                                             const char *name);

/* Optional engine-owned guest memory write helper (task 5.5). The core
 * provides a zero-initialized struct pointer in weft_engine_config; the
 * engine fills the callbacks during init. write_guest returns 1 on success and
 * performs temporary host-page write enable + permission/protection-tree
 * restore so slots spanning host pages can be patched. No new engine export
 * symbol is added. */
typedef struct weft_engine_memory_ops {
    size_t struct_size;
    void  *user;
    int  (*write_guest)(void *user, uintptr_t addr, const void *src,
                        size_t len);
    int  (*set_protection)(void *user, uintptr_t addr, size_t len, int prot);
    int  (*get_protection)(void *user, uintptr_t addr, int *out_prot);
} weft_engine_memory_ops;

typedef struct weft_engine_config {
    const char   *library_paths;
    int           dynarec;
    int           trace;
    const char   *log_path;
    weft_exit_policy exit_policy;
    int           host_dispatch_signal;
    size_t        guest_stack_size;
    size_t        struct_size;          /* 必须为 sizeof(weft_engine_config) */
    uint32_t      abi_version;          /* 必须为 WEFT_ABI_VERSION */
    weft_engine_library_policy_fn library_policy;
    void         *library_policy_user;
    weft_engine_memory_ops *memory_ops;
    int           library_policy_is_default; /* 1 when hook matches shared default policy */
    /* Internal helper-lifetime owner ID (0 for normal host engine init, set
     * by weft-exec from its private config). Guest helpers spawned by an
     * embedded engine monitor this host process and terminate when it exits. */
    uint32_t      host_pid;
} weft_engine_config;

WEFT_API int         weft_engine_init(const weft_engine_config *cfg, weft_engine **out);
WEFT_API void        weft_engine_cleanup(weft_engine *e);
WEFT_API void       *weft_engine_dlopen(weft_engine *e, const char *path, int mode);
WEFT_API void       *weft_engine_dlsym(weft_engine *e, void *handle, const char *name);
WEFT_API int         weft_engine_dlclose(weft_engine *e, void *handle);
/* Standard libc requests (e.g. RTLD_DI_LINKMAP) keep their public values.
 * Internal control requests must use the typed, versioned request structs and
 * request IDs from weft_engine_protocol.h. */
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
 * Generic callback bridge dispatcher hook (task 4.5/3.5).
 *
 * weft_engine_make_callback_bridge() requires an installed generic dispatcher,
 * except for the explicit safe scalar whitelist iFi/iFii/dFd/dFdd (which call
 * the native host function with the matching C signature directly). Without
 * a dispatcher any other signature fails with a clear dlerror diagnostic
 * instead of looking up a NBL signature in box64's primitive wrapper table.
 * Setting a dispatcher lets Weft core (task 4.7) route arbitrary NBL
 * signatures through the generic 4.2/4.4 dispatcher:
 *   - the bridge wrapper captures the guest x86_64 registers (including rsp
 *     for direct stack access) and invokes `fn(user, host_entry, signature,
 *     token, in_regs, out_regs, x87_ret, out_flags, errbuf, errlen)`;
 *   - `out_regs` starts as a copy of `in_regs`; on WEFT_OK the engine writes
 *     rax/rdx/xmm0/xmm1 back to the guest. Set WEFT_ENGINE_CALLBACK_X87_RETURN
 *     in `*out_flags` when `x87_ret` holds an 80-bit x87 return value ('D' or
 *     x87-class aggregate), which the engine pushes onto the guest x87 stack;
 *   - returning a non-zero weft_status fails the bridge call: return
 *     registers are zeroed (including a zero x87 return slot for x87 return
 *     signatures), engine dlerror records the diagnostic, and no host call is
 *     made.
 * Pass fn == NULL to clear the dispatcher; subsequent bridge creation fails
 * except for the explicit scalar whitelist. An existing bridge whose signature
 * requires the dispatcher and is invoked without one fails with a recorded
 * dlerror diagnostic. The hook is process-global engine state like the rest of
 * weft_engine_* and is exported only for Weft core wiring.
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
 * Invalidate the stable callback bridge record for host_entry and signature.
 * The record and its bridge pointer remain allocated until engine cleanup so
 * stale alternate mappings can never point at freed memory; the bridge is
 * marked inactive and subsequent calls through it return zero without
 * touching host state. Re-registering the same host_entry + signature through
 * weft_engine_make_callback_bridge() reuses the stable bridge record and
 * updates its dispatch token; it does not create a fresh bridge or leave a
 * residual alternate mapping. A different signature for the same host_entry
 * is rejected as a conflict because the alternate target cannot be replaced.
 */
WEFT_API int         weft_engine_invalidate_callback_bridge(
    weft_engine *e, const void *host_entry, const char *signature);

/*
 * Embedded guest-executable entry point used by the `weft-exec` launcher.
 *
 * Runs an x86_64 ELF executable as a standalone guest process in the current
 * process.  guest_argv0 is the caller-visible argv[0] (or NULL to use the
 * target path); argv[0] is the launcher path and argv[1] is the x86_64
 * executable with the remaining entries passed to the guest.  cfg carries the
 * parent engine's explicit library search/dynarec/signal/stack settings.  envp
 * is the exact guest environment (including any "_=" entry), auxv is the
 * kernel auxiliary vector captured before envp is replaced (NULL when no
 * kernel auxv is available), and status_fd (when >= 0) receives an early
 * load-status record for posix_spawn handshakes.  On load failure the engine
 * rolls back its global/TLS state and returns a negative Weft status; a
 * rollback leaves the entry point retryable in the same process.  A successful
 * entry is one-shot for the process lifetime and must be called before
 * weft_engine_init() in a fresh process; it returns the guest exit code only
 * when the guest main returns, otherwise the process exits.
 */
WEFT_API int         weft_engine_exec_main(const weft_engine_config *cfg,
                                           const char *guest_argv0,
                                           int argc,
                                           const char *const argv[],
                                           char *const envp[],
                                           int status_fd,
                                           const void *auxv);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_ENGINE_H */
