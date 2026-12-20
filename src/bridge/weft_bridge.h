#ifndef WEFT_BRIDGE_H
#define WEFT_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#include "weft_types.h"
#include "weft_engine.h"
#include "sig/weft_sig.h"
#include "abi/weft_abi.h"
#include "abi/classify.h"
#include "registry/weft_registry.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Generic guest(x86_64) -> host(Native) callback dispatcher and hostfunc
 * registration/token helpers (task 4.2).
 *
 * The dispatcher consumes an x86_64 SysV guest register frame, unpacks
 * arguments (GPRs rdi/rsi/rdx/rcx/r8/r9, XMM0-7, then the stack argument
 * area at [rsp+8]), invokes the host function through weft_stub (libffi),
 * and writes the return value back into the x86_64 return convention
 * (rax/rdx, xmm0/xmm1, x87 return buffer, or hidden sret guest memory).
 *
 * No global mutable state, no stdout/stderr output, no abort().
 */

/* Optional guest memory access hooks. When read/write are NULL, guest
 * addresses are treated as directly addressable host virtual addresses
 * (matching box64's shared address space); this is also convenient for
 * unit-test mock guest memory. */
typedef struct weft_bridge_mem_ops {
    void *user;
    int (*read)(void *user, uint64_t addr, void *dst, size_t len);
    int (*write)(void *user, uint64_t addr, const void *src, size_t len);
} weft_bridge_mem_ops;

typedef struct weft_bridge_frame {
    /* in: entry guest registers; out: input regs with return regs updated */
    weft_guest_regs regs;
    /* out: raw x87 80-bit return value for long double ('D') / x87 class */
    unsigned char x87_ret[16];
    /* optional guest memory hooks for stack reads and pointer/sret writes */
    weft_bridge_mem_ops mem;
    /* Optional guest stack bounds for direct-memory fast paths. Zero means
     * unknown (legacy tests/direct callers); real engine callers in 4.6 fill
     * the configured per-thread guest stack lo/hi. In direct mode (no mem
     * hooks), A-tail va_list/reg_save/overflow reads must stay within these
     * bounds when supplied. */
    uint64_t stack_lo;
    uint64_t stack_hi;
    /* Optional general guest memory bounds (for direct sret/pointer writes
     * that may live in guest heap outside the stack). Zero means unknown;
     * strict isolation should supply weft_bridge_mem_ops or these bounds. */
    uint64_t guest_lo;
    uint64_t guest_hi;
} weft_bridge_frame;

/*
 * Unpack x86_64 guest arguments for signature `sig` into host ABI values.
 * Hidden sret pointer (if return type is MEMORY class) is consumed from rdi
 * and returned via `out_sret_addr` (may be NULL if not needed).
 *
 * On success `*out_args` is a heap array of `sig->arg_count` values. MEMORY
 * values own a heap buffer through `ptr`; release with
 * weft_bridge_values_free(*out_args, sig->arg_count).
 */
int weft_bridge_unpack_args(const weft_sig_parsed *sig,
                            const weft_bridge_frame *frame,
                            weft_abi_value **out_args,
                            size_t *out_count,
                            uint64_t *out_sret_addr,
                            char *errbuf, size_t errlen);

void weft_bridge_values_free(weft_abi_value *args, size_t count);

/*
 * Write a host return value into the x86_64 output frame according to
 * `ret_type` / `x86` SysV return registers. `sret_addr` is the guest hidden
 * sret pointer captured during unpack (0 when not applicable).
 */
int weft_bridge_pack_return(const weft_sig_type *ret_type,
                            const weft_abi_value *ret_value,
                            uint64_t sret_addr,
                            const weft_bridge_mem_ops *mem,
                            const weft_bridge_frame *in_frame,
                            weft_bridge_frame *out,
                            char *errbuf, size_t errlen);

/* Direct host call using already-parsed signature and optional registry
 * entry for callback/vaargs metadata. `entry` must be a host function
 * pointer. Supports fixed signatures and basic runtime-signature variadic
 * hostfunc metadata (with_callback / with_callback_arg); NULL_TERMINATED
 * vaargs policy and va_list 'A' conversion are deferred to task 4.4 and
 * return WEFT_ERR_UNSUPPORTED. */
int weft_bridge_call_direct(const void *entry,
                            const weft_sig_parsed *parsed,
                            const weft_reg_entry *meta,
                            const weft_bridge_frame *in,
                            weft_bridge_frame *out,
                            char *errbuf, size_t errlen);

/* Call a live registry entry (host_entry + parsed signature + metadata).
 * Non-callable hostdata entries return a conflict; using a stale/unregistered
 * entry pointer is caller UB. */
int weft_bridge_call_entry(const weft_reg_entry *entry,
                           const weft_bridge_frame *in,
                           weft_bridge_frame *out,
                           char *errbuf, size_t errlen);

/* Dispatcher entry points: look up the active entry bound to token in the
 * registry, then call it. Unregistered tokens return NOT_FOUND with a
 * diagnostic; old/unregistered bridge pointers are caller UB. */
int weft_bridge_dispatch_frame(weft_registry *reg, uint32_t token,
                               const weft_bridge_frame *in,
                               weft_bridge_frame *out,
                               char *errbuf, size_t errlen);

/* Convenience wrapper around dispatch_frame using only weft_guest_regs and
 * direct host memory. out_regs may alias guest_regs. Note: x87 long double
 * return bytes are not exposed by this wrapper; use the frame API for 'D'. */
int weft_bridge_dispatch(weft_registry *reg, uint32_t token,
                         const weft_guest_regs *guest_regs,
                         weft_guest_regs *out_regs,
                         char *errbuf, size_t errlen);

/* ---- hostfunc registration / lookup / mock bridge token helpers ---- */

/* Register hostfunc and bind a mock bridge pointer with a registry-allocated
 * monotonic token (token = entry->token after success). */
int weft_hostfunc_register(weft_registry *reg, const void *entry,
                           const char *name, const char *signature,
                           const weft_reg_entry **out);
int weft_hostfunc_register_with_callback(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    const weft_reg_entry **out);
int weft_hostfunc_register_with_callback_arg(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    int callback_arg_index, const weft_reg_entry **out);
int weft_hostfunc_register_with_vaargs_policy(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, weft_vaargs_policy policy, char vaargs_type,
    int include_terminator, const weft_reg_entry **out);

/* Register and optionally bind an explicit engine bridge address/token
 * (task 4.5 hook). If guest_bridge is NULL no bridge binding is made. */
int weft_hostfunc_register_bridge(weft_registry *reg, const void *entry,
                                  const char *name, const char *signature,
                                  void *guest_bridge, uint32_t token,
                                  const weft_reg_entry **out);

/* Bind explicit bridge to an already registered active entry. */
int weft_hostfunc_bind_bridge(weft_registry *reg, const void *entry,
                              const char *name, void *guest_bridge,
                              uint32_t token);

int weft_hostfunc_unregister(weft_registry *reg, const void *entry,
                             const char *name);

/* Active-only name lookup (hostdata vs func kind filter via registry). */
/* Task 3.3: find helpers return an entry with an acquired reference; callers
 * must pair a successful lookup with weft_registry_entry_release(). */
int weft_hostfunc_find_by_name(weft_registry *reg, const char *name,
                               weft_reg_kind kind,
                               const weft_reg_entry **out);

/* Active-only token lookup; unregistered tokens return NOT_FOUND. */
int weft_hostfunc_find_by_token(weft_registry *reg, uint32_t token,
                                const weft_reg_entry **out);

int weft_hostfunc_dispatch(weft_registry *reg, uint32_t token,
                           const weft_bridge_frame *in,
                           weft_bridge_frame *out,
                           char *errbuf, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_BRIDGE_H */
