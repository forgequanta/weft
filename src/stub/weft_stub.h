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
 * Host libffi call stub / closure wrapper (portable libffi host side).
 * Raw CIF/closure objects are per-object owned; the convenience/cached CIF
 * entry points use a bounded internal thread-safe cache (see below). No
 * abort/stderr output.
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
 * CIF lifecycle. The CIF owns a deep copy of the complete ret/arg type tree,
 * so caller AST/strings may be released immediately after creation. A CIF is
 * reference-counted internally; weft_stub_cif_destroy() releases the caller's
 * reference. Destroying a CIF obtained from the cached variants below only
 * drops the caller pin: cached CIFs stay alive until cache eviction/clear or
 * the last in-flight call releases them.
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

/*
 * Cached CIF variants used by bridge/vaargs/runtime callback and closure
 * paths. The cache is content-keyed by the complete ret/promoted-arg type
 * fingerprint (including nargs/nfixed), bounded LRU with refcounted entries
 * (so held closures/callers keep their CIF alive past eviction/clear),
 * thread-safe, and builds missing entries (type tree + ffi_prep_cif*)
 * outside the cache lock. Returned CIFs must be released with
 * weft_stub_cif_destroy(). Entries are self-contained deep-owned type trees,
 * so context unload/unregistration invalidation via
 * weft_stub_cif_cache_clear() cannot leave dangling type pointers.
 */
int weft_stub_cif_from_sig_cached(const weft_sig_parsed *sig,
                                  weft_stub_cif **out,
                                  char *errbuf, size_t errlen);

int weft_stub_cif_from_types_cached(const weft_sig_type *ret_type,
                                    const weft_sig_type *arg_types,
                                    size_t nargs, size_t nfixed,
                                    weft_stub_cif **out,
                                    char *errbuf, size_t errlen);

void weft_stub_cif_cache_clear(void);
void weft_stub_cif_cache_after_fork(void);

/*
 * Test-visible cache diagnostics (internal, hidden, never exported from
 * libweft.so/libweft-engine.so). Reset only clears counters; entries and
 * live_cifs remain accurate.
 */
typedef struct weft_stub_cif_cache_stats {
    size_t entries;
    size_t max_entries;
    size_t max_key_bytes;
    uint64_t hits;
    uint64_t misses;
    uint64_t builds;
    uint64_t published;
    uint64_t evictions;
    uint64_t clears;
    uint64_t bypasses;
    uint64_t losers;
    uint64_t after_forks;
    int64_t live_cifs;
} weft_stub_cif_cache_stats;

void weft_stub_cif_cache_stats_get(weft_stub_cif_cache_stats *out);
void weft_stub_cif_cache_stats_reset(void);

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
 * WEFT_ERR_UNSUPPORTED and explains that callers need an explicit
 * per-signature closure or a closure cache keyed by runtime signature. It
 * never silently creates a wrong-signature closure.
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
