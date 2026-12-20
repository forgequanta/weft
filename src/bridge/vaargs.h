#ifndef WEFT_BRIDGE_VAARGS_H
#define WEFT_BRIDGE_VAARGS_H

#include <stddef.h>
#include <stdint.h>

#include "bridge/weft_bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Sentinel value stored in the extra slot after the declared LoongArch64 host
 * va_list image slots (internal/test-shared contract; not a public ABI). */
#define WEFT_HOST_VA_LIST_SENTINEL UINT64_C(0x53454E54494E454C)

/*
 * Variadic hostfunc dispatch extension (task 4.4).
 *
 * Bridges the task 3.5 runtime-signature / NULL_TERMINATED / va_list models
 * with the task 4.2 guest-frame dispatcher. It is an additive entry point:
 * 4.7 / 4.5 should call weft_bridge_vaargs_call_entry() (or
 * weft_bridge_vaargs_dispatch_frame()) for entries whose signature is
 * variadic ('V') or ends in va_list ('A'); fixed signatures are delegated
 * to the 4.2 weft_bridge_call_entry() path unchanged.
 *
 * Supported metadata:
 *  - with_callback: fixed signature ending V or A, c_entry signature vFpp
 *    returning a complete NBL runtime signature (retFargs); ctx is the last
 *    named fixed argument;
 *  - with_callback_arg: same, ctx is callback_arg_index among named fixed
 *    args; trailing A reads runtime varargs from the guest x86_64 va_list;
 *  - with_vaargs_policy: NULL_TERMINATED scans pointer varargs in
 *    registers/stack until NULL; include_terminator includes/excludes the
 *    NULL sentinel in the host variadic call list.
 *
 * Stack arguments and A-tail va_list/register-save/overflow slots are read
 * lazily through bridge frame mem hooks or validated against stack_lo/hi
 * bounds (see src/abi/frame.c); no fixed 4096-byte stack window is assumed.
 */

/* Delegate fixed entries to 4.2; handle variadic/A entries here. */
int weft_bridge_vaargs_call_entry(const weft_reg_entry *entry,
                                  const weft_bridge_frame *in,
                                  weft_bridge_frame *out,
                                  char *errbuf, size_t errlen);

int weft_bridge_vaargs_call_direct(const void *entry,
                                   const char *fixed_signature,
                                   const weft_sig_parsed *fixed_sig,
                                   const weft_reg_entry *meta,
                                   const weft_bridge_frame *in,
                                   weft_bridge_frame *out,
                                   char *errbuf, size_t errlen);

int weft_bridge_vaargs_dispatch_frame(weft_registry *reg, uint32_t token,
                                      const weft_bridge_frame *in,
                                      weft_bridge_frame *out,
                                      char *errbuf, size_t errlen);

int weft_bridge_vaargs_dispatch(weft_registry *reg, uint32_t token,
                                const weft_guest_regs *guest_regs,
                                weft_guest_regs *out_regs,
                                char *errbuf, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_BRIDGE_VAARGS_H */
