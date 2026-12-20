#ifndef WEFT_ABI_VAARGS_H
#define WEFT_ABI_VAARGS_H

#include <stddef.h>
#include <stdint.h>

#include "abi/classify.h"
#include "abi/weft_abi.h"
#include "sig/weft_sig.h"
#include "weft_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * x86_64 SysV va_list / variadic argument packing and runtime-signature
 * model for task 3.5 (and consumed by 3.7 / 4.2 / 4.4).
 *
 * Pure object/function API: no global mutable state, no abort(), no stderr
 * output. Errors are negative weft_status values and optional messages.
 */

#define WEFT_X64_VA_LIST_SIZE 24u
#define WEFT_X64_VA_GP_MAX 6u
#define WEFT_X64_VA_FP_MAX 8u
#define WEFT_X64_VA_GP_SAVE_OFFSET 0u
#define WEFT_X64_VA_FP_SAVE_OFFSET 48u
#define WEFT_X64_VA_FP_SLOT_SIZE 16u
#define WEFT_X64_VA_REG_SAVE_SIZE \
    ((WEFT_X64_VA_GP_MAX * 8u) + (WEFT_X64_VA_FP_MAX * 16u)) /* 176 */

/*
 * x86_64 SysV va_list: 24 bytes, 8-byte aligned.
 * When a C prototype takes a va_list parameter (array of 1 struct), the
 * parameter decays to a pointer to this structure.
 */
typedef struct weft_va_list_x64 {
    uint32_t gp_offset;
    uint32_t fp_offset;
    void *overflow_arg_area;
    void *reg_save_area;
} weft_va_list_x64;

/* Validate/initialize a raw va_list. gp_offset must be a multiple of 8 in
 * [0,48]; fp_offset must be 48 + multiple of 16 in [48,176]. */
int weft_va_list_x64_offsets_valid(uint32_t gp_offset, uint32_t fp_offset);

int weft_va_list_x64_init(weft_va_list_x64 *ap,
                          void *reg_save_area,
                          uint32_t gp_offset,
                          uint32_t fp_offset,
                          void *overflow_arg_area,
                          char *errbuf, size_t errlen);

/* Copy a va_list without sharing its backing storage allocations (pointers
 * to reg_save_area/overflow_arg_area are shared, as in C va_copy). */
int weft_va_list_x64_copy(const weft_va_list_x64 *src,
                          weft_va_list_x64 *dst,
                          char *errbuf, size_t errlen);

/* Read the next argument of `type` from ap and advance ap's cursor.
 * Supports integers/pointers/floats/doubles, long double (16-byte aligned
 * overflow slot), and structs/unions (register or memory slots).
 * Unsupported types/complex aggregates (e.g. aggregates containing long
 * double, va_list/varargs markers) return WEFT_ERR_UNSUPPORTED. */
int weft_va_list_x64_arg(weft_va_list_x64 *ap,
                         const weft_sig_type *type,
                         weft_abi_value *out,
                         char *errbuf, size_t errlen);

/* Non-mutating convenience: read first argument from a fresh copy of ap. */
int weft_va_list_x64_first(const weft_va_list_x64 *ap,
                           const weft_sig_type *type,
                           weft_abi_value *out,
                           char *errbuf, size_t errlen);

/* ---- default promotions / runtime signature parsing ---- */

/* Parse a complete NBL runtime signature string (e.g. "iFiii", "vFppp")
 * using weft_sig_parse; returned AST is owned by caller (weft_sig_free). */
int weft_va_parse_runtime_signature(const char *runtime_sig,
                                    weft_sig_parsed **out,
                                    char *errbuf, size_t errlen);

/* Default argument promotion: F32->F64, U8/I8/U16/I16->I32; other non-marker
 * types copy unchanged. */
int weft_va_promote_type(const weft_sig_type *in, weft_sig_type *out,
                         char *errbuf, size_t errlen);

/* Promote a raw value according to raw_type; fills promoted_type and out.
 * For F32 values, input kind must be F32 and output is F64 bits.
 * For small integers, input kind must be INT and output is INT with a
 * 32-bit sign/zero-extended int pattern in low bits. */
int weft_va_promote_value(const weft_sig_type *raw_type,
                          const weft_abi_value *in,
                          weft_sig_type *promoted_type,
                          weft_abi_value *out,
                          char *errbuf, size_t errlen);

/* ---- x86_64 variadic call frame construction ---- */

/*
 * Build a complete x86_64 SysV call frame from fixed args of fixed_sig and
 * runtime varargs (var_types + raw var_args, with default promotions applied).
 * - fixed_sig may end in V (fixed_sig->is_variadic=1) or have no V marker;
 *   if it ends in A (last arg kind WEFT_SIG_VA_LIST), the A argument is mapped
 *   to a pointer argument and var_count must be 0 (build the va_list
 *   separately and pass its pointer as the A value).
 * - frame->rax low 8 bits (AL) is set to SSE registers used for variadic
 *   calls (fixed_sig->is_variadic or var_count>0); non-variadic leaves it 0.
 * - Caller supplies frame->stack/stack_size before call (zero-initialized
 *   frame; stack may be NULL if no stack bytes are needed).
 */
int weft_va_build_call_frame(const weft_sig_parsed *fixed_sig,
                             const weft_abi_value *fixed_args,
                             const weft_sig_type *var_types,
                             const weft_abi_value *var_args,
                             size_t var_count,
                             void *sret_buf, size_t sret_size,
                             weft_x64_call_frame *frame,
                             char *errbuf, size_t errlen);

/*
 * Build a complete x86_64 va_list (plus backing register-save and overflow
 * storage owned by builder) from fixed named args and runtime varargs.
 * fixed_sig is the function signature whose named args are fixed_sig->args
 * (must not end in A). Default promotions apply to var_types/var_args.
 * Call builder_destroy() when done; b->list remains valid until then. For a
 * guest function taking a va_list parameter, pass &b->list as the A pointer
 * argument in weft_va_build_call_frame().
 */
typedef struct weft_va_list_builder {
    unsigned char reg_save_area[WEFT_X64_VA_REG_SAVE_SIZE];
    unsigned char *stack;
    size_t stack_size;
    void *dummy_sret;
    weft_va_list_x64 list;
} weft_va_list_builder;

int weft_va_list_x64_build(const weft_sig_parsed *fixed_sig,
                           const weft_abi_value *fixed_args,
                           const weft_sig_type *var_types,
                           const weft_abi_value *var_args,
                           size_t var_count,
                           weft_va_list_builder *out_builder,
                           char *errbuf, size_t errlen);

void weft_va_list_builder_destroy(weft_va_list_builder *b);

/* ---- runtime hostfunc model / policy (for 4.4) ---- */

typedef enum weft_vaargs_source {
    WEFT_VAARGS_SOURCE_NONE = 0,
    WEFT_VAARGS_SOURCE_CALLBACK = 1,      /* with_callback: default ctx */
    WEFT_VAARGS_SOURCE_CALLBACK_ARG = 2,  /* with_callback_arg: index */
    WEFT_VAARGS_SOURCE_NULL_TERMINATED = 3
} weft_vaargs_source;

typedef struct weft_vaargs_plan {
    weft_sig_parsed *fixed;       /* owned parsed register_hostfunc signature */
    weft_sig_parsed *runtime;     /* owned parsed runtime NBL signature (callback) */
    weft_vaargs_source source;
    int callback_arg_index;       /* -1 default last fixed arg, >=0 explicit */
    weft_vaargs_policy policy;
    char vaargs_type;
    int include_terminator;
    size_t named_count;           /* fixed args before V/A tail marker */
    size_t frame_fixed_count;     /* fixed frame args incl. A pointer if tail A */
    int tail_is_va_list;          /* 1 if fixed signature ends with A */
} weft_vaargs_plan;

/*
 * Parse a register_hostfunc_with_callback / _arg model.
 * fixed_signature must end in V or A; runtime_signature is a complete NBL
 * signature read from c_entry (e.g. "iFiii" or "vFppp").
 * callback_arg_index = -1 selects with_callback default context (last fixed
 * arg before V/A); >=0 selects with_callback_arg fixed arg index.
 */
int weft_vaargs_plan_parse(const char *fixed_signature,
                           const char *runtime_signature,
                           int callback_arg_index,
                           weft_vaargs_plan *out,
                           char *errbuf, size_t errlen);

/*
 * Validate a register_hostfunc_with_vaargs_policy configuration.
 *
 * Shared rule for registration-time and runtime-planning paths:
 *  - policy must be WEFT_VAARGS_NONE or WEFT_VAARGS_NULL_TERMINATED;
 *  - include_terminator must be 0 or 1;
 *  - vaargs_type must be 0 or a valid NBL scalar type character;
 *  - NONE requires vaargs_type==0 and include_terminator==0;
 *  - NULL_TERMINATED requires a non-zero type and currently supports only
 *    pointer elements ('p'), returning WEFT_ERR_UNSUPPORTED otherwise.
 * Returns WEFT_OK, WEFT_ERR_INVALID or WEFT_ERR_UNSUPPORTED and optionally
 * writes a human-readable message.
 */
int weft_vaargs_policy_validate(weft_vaargs_policy policy,
                                char vaargs_type,
                                int include_terminator,
                                char *errbuf, size_t errlen);

/*
 * Parse a register_hostfunc_with_vaargs_policy model.
 * fixed_signature must end in V. NULL_TERMINATED currently only supports
 * vaargs_type='p' (NBL 0.8.53 constraint); other types return
 * WEFT_ERR_UNSUPPORTED. include_terminator=1 includes the NULL sentinel in
 * the complete argument list (NBL semantics); 0 excludes it.
 */
int weft_vaargs_plan_parse_policy(const char *fixed_signature,
                                  weft_vaargs_policy policy,
                                  char vaargs_type,
                                  int include_terminator,
                                  weft_vaargs_plan *out,
                                  char *errbuf, size_t errlen);

void weft_vaargs_plan_destroy(weft_vaargs_plan *plan);

/* Select the fixed argument passed as ctx to the runtime-signature callback:
 * default = last fixed argument before V/A; explicit = callback_arg_index.
 * fixed_args must contain at least plan->named_count entries. */
int weft_vaargs_plan_callback_arg(const weft_vaargs_plan *plan,
                                  const weft_abi_value *fixed_args,
                                  const weft_abi_value **out_ctx,
                                  char *errbuf, size_t errlen);

/* Runtime vararg type list for a callback plan (raw parsed types from
 * runtime_signature; caller-owned by plan). */
int weft_vaargs_plan_var_types(const weft_vaargs_plan *plan,
                               const weft_sig_type **out_types,
                               size_t *out_count,
                               char *errbuf, size_t errlen);

/*
 * Decode a complete hostfunc call argument list from an x86_64 guest call
 * frame according to a callback plan, into out_args (values only, in order):
 *  - V-tail plan: fixed frame args + promoted runtime varargs read from the
 *    frame (registers/stack according to SysV ABI).
 *  - A-tail plan: fixed frame args including the A pointer, then promoted
 *    runtime varargs read from the x86_64 va_list pointed to by the A arg.
 */
int weft_vaargs_decode_plan(const weft_vaargs_plan *plan,
                            const weft_x64_call_frame *guest_frame,
                            weft_abi_value *out_args,
                            size_t out_capacity,
                            size_t *out_count,
                            char *errbuf, size_t errlen);

/*
 * Decode fixed args plus NULL-terminated pointer varargs from an x86_64
 * guest call frame according to a NULL_TERMINATED plan. Scans pointer
 * varargs (registers then stack) until NULL. If include_terminator is true,
 * the trailing NULL is included as an additional pointer argument; if false
 * it is omitted. Returns WEFT_ERR_INVALID if no terminator is found within
 * out_capacity/stack bounds (never reads beyond stack_size).
 */
int weft_vaargs_apply_policy(const weft_vaargs_plan *plan,
                             const weft_x64_call_frame *guest_frame,
                             weft_abi_value *out_args,
                             size_t out_capacity,
                             size_t *out_count,
                             char *errbuf, size_t errlen);

/* Unified guest-frame view variants (task 4.4). Implemented in
 * src/stub/va_pack.c on top of src/abi/frame.c; callers that own a
 * weft_frame_view (bridge dispatcher with mem_ops/stack bounds) use these,
 * while the legacy plan/policy functions above remain direct-memory
 * wrappers preserving old unit-test contracts. allocate_memory!=0 makes
 * MEMORY arguments use owned host buffers (release with
 * weft_frame_values_free). */
struct weft_frame_view;
int weft_vaargs_decode_plan_view(const weft_vaargs_plan *plan,
                                 struct weft_frame_view *view,
                                 weft_abi_value *out_args,
                                 size_t out_capacity,
                                 size_t *out_count,
                                 int allocate_memory,
                                 char *errbuf, size_t errlen);
int weft_vaargs_apply_policy_view(const weft_vaargs_plan *plan,
                                  struct weft_frame_view *view,
                                  weft_abi_value *out_args,
                                  size_t out_capacity,
                                  size_t *out_count,
                                  int allocate_memory,
                                  char *errbuf, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_ABI_VAARGS_H */
