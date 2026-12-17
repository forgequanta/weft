#ifndef WEFT_STUB_H
#define WEFT_STUB_H

#include <stddef.h>
#include <stdint.h>
#include <ffi.h>

#include "weft_types.h"
#include "sig/weft_sig.h"
#include "abi/weft_abi.h"
#include "abi/classify.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Host libffi call stub / closure wrapper (host LoongArch64 side).
 * Pure per-object state, no global mutable state, no abort/stderr output.
 *
 * Value model uses weft_abi_value from abi/classify.h:
 *   - INT: integer/pointer in u64
 *   - F32/F64: IEEE bits in low bits of u64
 *   - LONG_DOUBLE: raw x87 extended bytes in bytes[16]; stub converts to/from
 *     host IEEE binary128 at the libffi boundary
 *   - MEMORY: aggregate bytes at ptr/size; small aggregate returns are copied
 *     inline to bytes[16], large aggregate returns (>16B) require the caller
 *     to pre-set ret_out->ptr/ret_out->size as the destination buffer.
 */

typedef struct weft_stub_type weft_stub_type;
typedef struct weft_stub_cif weft_stub_cif;
typedef struct weft_stub_closure weft_stub_closure;

/* Build a standalone ffi_type tree from a parsed type (arrays in structs
 * expanded, unions <=8B mapped to integer, >8B unions/unsupported -> error). */
int weft_stub_type_from_sig(const weft_sig_type *type,
                            weft_stub_type **out,
                            char *errbuf, size_t errlen);

/* Build an integer storage-unit ffi_type from a 3.2 aggregate layout
 * (bitfield structs of size 1/2/4/8 map to uint8/16/32/64; others error). */
int weft_stub_type_from_layout(const weft_abi_struct_layout *layout,
                               weft_stub_type **out,
                               char *errbuf, size_t errlen);

ffi_type *weft_stub_type_ffi(const weft_stub_type *type);
size_t weft_stub_type_size(const weft_stub_type *type);
void weft_stub_type_destroy(weft_stub_type *type);

/*
 * CIF lifecycle. The types/AST referenced by the CIF (weft_sig_type fields
 * pointers) must outlive the CIF; scalar/aggregate type descriptors are
 * shallow-copied by the CIF.
 *
 * weft_stub_cif_from_sig rejects signatures containing 'V'; for variadic
 * calls use weft_stub_cif_from_types with the complete promoted argument type
 * list and nfixed < nargs (ffi_prep_cif_var).
 */
int weft_stub_cif_from_sig(const weft_sig_parsed *sig,
                           weft_stub_cif **out,
                           char *errbuf, size_t errlen);

int weft_stub_cif_from_types(const weft_sig_type *ret_type,
                             const weft_sig_type *arg_types,
                             size_t nargs, size_t nfixed,
                             weft_stub_cif **out,
                             char *errbuf, size_t errlen);

void weft_stub_cif_destroy(weft_stub_cif *cif);

int weft_stub_cif_call(weft_stub_cif *cif, void *fn,
                       const weft_abi_value *args,
                       weft_abi_value *ret_out,
                       char *errbuf, size_t errlen);

/* Convenience wrappers: create CIF, call, destroy. */
int weft_stub_call(void *fn, const weft_sig_parsed *sig,
                   const weft_abi_value *args,
                   weft_abi_value *ret_out,
                   char *errbuf, size_t errlen);

int weft_stub_call_var(void *fn,
                       const weft_sig_type *ret_type,
                       const weft_sig_type *arg_types,
                       size_t nargs, size_t nfixed,
                       const weft_abi_value *args,
                       weft_abi_value *ret_out,
                       char *errbuf, size_t errlen);

/*
 * libffi closure wrapper. The closure callback receives typed argument values
 * and fills *ret; closure return values are written to libffi return storage
 * with ffi_arg promotion for sub-8-byte integer/union returns.
 */
typedef int (*weft_stub_callback_fn)(void *userdata,
                                     const weft_abi_value *args,
                                     size_t arg_count,
                                     weft_abi_value *ret,
                                     char *errbuf, size_t errlen);

int weft_stub_closure_create(const weft_sig_parsed *sig,
                             weft_stub_callback_fn callback,
                             void *userdata,
                             weft_stub_closure **out,
                             char *errbuf, size_t errlen);

/* Static complete variadic CIF closure (nfixed < nargs uses
 * ffi_prep_cif_var with fully known promoted types). */
int weft_stub_closure_create_types(const weft_sig_type *ret_type,
                                   const weft_sig_type *arg_types,
                                   size_t nargs, size_t nfixed,
                                   weft_stub_callback_fn callback,
                                   void *userdata,
                                   weft_stub_closure **out,
                                   char *errbuf, size_t errlen);

int weft_stub_closure_call(weft_stub_closure *closure,
                           const weft_abi_value *args,
                           weft_abi_value *ret_out,
                           char *errbuf, size_t errlen);

void *weft_stub_closure_entry(const weft_stub_closure *closure);
void weft_stub_closure_destroy(weft_stub_closure *closure);

/*
 * Dynamic runtime-signature variadic closure fallback hook.
 * libffi closure CIFs are static; this function always returns
 * WEFT_ERR_UNSUPPORTED and explains that callers need a closure cache keyed
 * by runtime signature or a custom LoongArch trampoline. It never silently
 * creates a wrong-signature closure.
 */
int weft_stub_closure_create_dynamic(const weft_sig_type *ret_type,
                                     weft_stub_callback_fn callback,
                                     void *userdata,
                                     void **out_entry,
                                     char *errbuf, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_STUB_H */
