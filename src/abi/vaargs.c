/* x86_64 SysV va_list traversal, default promotions and runtime hostfunc
 * variadic model (task 3.5). Pure/thread-safe, no global state, no abort. */
#include "abi/vaargs.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "abi/frame.h"

static void set_error(char *errbuf, size_t errlen, const char *fmt, ...)
{
    if (errbuf != NULL && errlen > 0) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(errbuf, errlen, fmt, ap);
        va_end(ap);
    }
}

/* ---- default promotions / runtime signature ---- */

int weft_va_promote_type(const weft_sig_type *in, weft_sig_type *out,
                         char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (in == NULL || out == NULL) {
        set_error(errbuf, errlen, "va_promote_type: NULL argument");
        return WEFT_ERR_INVALID;
    }
    switch (in->kind) {
    case WEFT_SIG_F32:
        *out = *in;
        out->kind = WEFT_SIG_F64;
        return WEFT_OK;
    case WEFT_SIG_U8:
    case WEFT_SIG_I8:
    case WEFT_SIG_U16:
    case WEFT_SIG_I16:
        *out = *in;
        out->kind = WEFT_SIG_I32;
        return WEFT_OK;
    case WEFT_SIG_VAARGS:
    case WEFT_SIG_VA_LIST:
    case WEFT_SIG_VOID:
        set_error(errbuf, errlen,
                  "va_promote_type: '%s' cannot be a variadic argument",
                  weft_sig_kind_name(in->kind));
        return WEFT_ERR_UNSUPPORTED;
    default:
        *out = *in;
        return WEFT_OK;
    }
}

int weft_va_promote_value(const weft_sig_type *raw_type,
                          const weft_abi_value *in,
                          weft_sig_type *promoted_type,
                          weft_abi_value *out,
                          char *errbuf, size_t errlen)
{
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (raw_type == NULL || in == NULL || promoted_type == NULL ||
        out == NULL) {
        set_error(errbuf, errlen, "va_promote_value: NULL argument");
        return WEFT_ERR_INVALID;
    }
    rc = weft_va_promote_type(raw_type, promoted_type, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    if (raw_type->kind == WEFT_SIG_F32) {
        float f;
        double d;
        uint32_t bits;
        if (in->kind != WEFT_ABI_VALUE_F32) {
            set_error(errbuf, errlen,
                      "va_promote_value: F32 requires F32 value");
            return WEFT_ERR_INVALID;
        }
        bits = (uint32_t)in->u64;
        memcpy(&f, &bits, sizeof(f));
        d = (double)f;
        memset(out, 0, sizeof(*out));
        out->kind = WEFT_ABI_VALUE_F64;
        memcpy(&out->u64, &d, sizeof(d));
        return WEFT_OK;
    }
    if (raw_type->kind == WEFT_SIG_U8 || raw_type->kind == WEFT_SIG_I8 ||
        raw_type->kind == WEFT_SIG_U16 || raw_type->kind == WEFT_SIG_I16) {
        if (in->kind != WEFT_ABI_VALUE_INT) {
            set_error(errbuf, errlen,
                      "va_promote_value: small int requires INT value");
            return WEFT_ERR_INVALID;
        }
        memset(out, 0, sizeof(*out));
        out->kind = WEFT_ABI_VALUE_INT;
        out->u64 = weft_abi_normalize_int(raw_type->kind, in->u64);
        return WEFT_OK;
    }
    *out = *in;
    return WEFT_OK;
}

int weft_va_parse_runtime_signature(const char *runtime_sig,
                                    weft_sig_parsed **out,
                                    char *errbuf, size_t errlen)
{
    weft_sig_parsed *parsed = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        *out = NULL;
    if (runtime_sig == NULL || out == NULL) {
        set_error(errbuf, errlen,
                  "va_parse_runtime_signature: NULL argument");
        return WEFT_ERR_INVALID;
    }
    rc = weft_sig_parse(runtime_sig, &parsed, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (parsed->is_variadic) {
        set_error(errbuf, errlen,
                  "runtime signature must not contain trailing V: %s",
                  runtime_sig);
        weft_sig_free(parsed);
        return WEFT_ERR_SIGNATURE;
    }
    *out = parsed;
    return WEFT_OK;
}

/* ---- x86_64 va_list ---- */

int weft_va_list_x64_offsets_valid(uint32_t gp_offset, uint32_t fp_offset)
{
    if (gp_offset > WEFT_X64_VA_GP_MAX * 8u || (gp_offset % 8u) != 0)
        return 0;
    if (fp_offset < WEFT_X64_VA_FP_SAVE_OFFSET ||
        fp_offset > WEFT_X64_VA_REG_SAVE_SIZE)
        return 0;
    if (((fp_offset - WEFT_X64_VA_FP_SAVE_OFFSET) % 16u) != 0)
        return 0;
    return 1;
}

int weft_va_list_x64_init(weft_va_list_x64 *ap,
                          void *reg_save_area,
                          uint32_t gp_offset,
                          uint32_t fp_offset,
                          void *overflow_arg_area,
                          char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (ap == NULL || reg_save_area == NULL || overflow_arg_area == NULL) {
        set_error(errbuf, errlen, "va_list_init: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (!weft_va_list_x64_offsets_valid(gp_offset, fp_offset)) {
        set_error(errbuf, errlen,
                  "va_list_init: invalid offsets gp=%u fp=%u",
                  gp_offset, fp_offset);
        return WEFT_ERR_INVALID;
    }
    ap->gp_offset = gp_offset;
    ap->fp_offset = fp_offset;
    ap->reg_save_area = reg_save_area;
    ap->overflow_arg_area = overflow_arg_area;
    return WEFT_OK;
}

int weft_va_list_x64_copy(const weft_va_list_x64 *src,
                          weft_va_list_x64 *dst,
                          char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (src == NULL || dst == NULL) {
        set_error(errbuf, errlen, "va_list_copy: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (!weft_va_list_x64_offsets_valid(src->gp_offset, src->fp_offset) ||
        src->reg_save_area == NULL || src->overflow_arg_area == NULL) {
        set_error(errbuf, errlen, "va_list_copy: invalid source va_list");
        return WEFT_ERR_INVALID;
    }
    *dst = *src;
    return WEFT_OK;
}

int weft_va_list_x64_arg(weft_va_list_x64 *ap,
                         const weft_sig_type *type,
                         weft_abi_value *out,
                         char *errbuf, size_t errlen)
{
    weft_frame_view view;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (ap == NULL || type == NULL || out == NULL) {
        set_error(errbuf, errlen, "va_arg: NULL argument");
        return WEFT_ERR_INVALID;
    }
    memset(&view, 0, sizeof(view));
    /* Direct legacy API: addresses are directly addressable host memory;
     * frame_read_mem still checks NULL/overflow/low-address rules. */
    return weft_frame_va_arg(&view, ap, type, out, 0, errbuf, errlen);
}

int weft_va_list_x64_first(const weft_va_list_x64 *ap,
                           const weft_sig_type *type,
                           weft_abi_value *out,
                           char *errbuf, size_t errlen)
{
    weft_va_list_x64 local;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    rc = weft_va_list_x64_copy(ap, &local, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    return weft_va_list_x64_arg(&local, type, out, errbuf, errlen);
}

/* ---- runtime hostfunc model ---- */

static void plan_zero(weft_vaargs_plan *plan)
{
    if (plan != NULL)
        memset(plan, 0, sizeof(*plan));
}

int weft_vaargs_plan_parse(const char *fixed_signature,
                           const char *runtime_signature,
                           int callback_arg_index,
                           weft_vaargs_plan *out,
                           char *errbuf, size_t errlen)
{
    weft_sig_parsed *fixed = NULL;
    weft_sig_parsed *runtime = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        plan_zero(out);
    if (fixed_signature == NULL || runtime_signature == NULL || out == NULL) {
        set_error(errbuf, errlen, "vaargs_plan_parse: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (callback_arg_index < -1) {
        set_error(errbuf, errlen,
                  "vaargs_plan_parse: invalid callback_arg_index %d",
                  callback_arg_index);
        return WEFT_ERR_INVALID;
    }

    rc = weft_sig_parse(fixed_signature, &fixed, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;

    {
        size_t i;
        int has_a = 0;
        int a_count = 0;
        for (i = 0; i < fixed->arg_count; ++i) {
            if (fixed->args[i].kind == WEFT_SIG_VA_LIST) {
                has_a = 1;
                a_count++;
            }
        }
        if (has_a &&
            (fixed->is_variadic || a_count > 1 || fixed->arg_count == 0 ||
             fixed->args[fixed->arg_count - 1].kind != WEFT_SIG_VA_LIST)) {
            set_error(errbuf, errlen,
                      "vaargs_plan_parse: a single trailing 'A' is only valid as the final argument and cannot be mixed with 'V'");
            weft_sig_free(fixed);
            return WEFT_ERR_SIGNATURE;
        }
    }

    if (!fixed->is_variadic &&
        !(fixed->arg_count > 0 &&
          fixed->args[fixed->arg_count - 1].kind == WEFT_SIG_VA_LIST)) {
        set_error(errbuf, errlen,
                  "vaargs_plan_parse: fixed signature must end in V or A: %s",
                  fixed_signature);
        weft_sig_free(fixed);
        return WEFT_ERR_SIGNATURE;
    }

    rc = weft_va_parse_runtime_signature(runtime_signature, &runtime, errbuf,
                                         errlen);
    if (rc != WEFT_OK) {
        weft_sig_free(fixed);
        return rc;
    }

    {
        weft_vaargs_plan plan;
        plan_zero(&plan);
        plan.fixed = fixed;
        plan.runtime = runtime;
        plan.tail_is_va_list =
            (!fixed->is_variadic && fixed->arg_count > 0 &&
             fixed->args[fixed->arg_count - 1].kind == WEFT_SIG_VA_LIST)
                ? 1
                : 0;
        plan.named_count = fixed->arg_count - (plan.tail_is_va_list ? 1u : 0u);
        plan.frame_fixed_count = fixed->arg_count;
        plan.callback_arg_index = callback_arg_index;
        if (callback_arg_index >= 0) {
            if ((size_t)callback_arg_index >= plan.named_count) {
                set_error(errbuf, errlen,
                          "vaargs_plan_parse: callback_arg_index %d out of "
                          "range [0,%zu)",
                          callback_arg_index, plan.named_count);
                weft_sig_free(fixed);
                weft_sig_free(runtime);
                return WEFT_ERR_SIGNATURE;
            }
            plan.source = WEFT_VAARGS_SOURCE_CALLBACK_ARG;
        } else {
            plan.source = WEFT_VAARGS_SOURCE_CALLBACK;
        }
        *out = plan;
    }
    return WEFT_OK;
}

static int valid_vaargs_type_char(char c)
{
    if (c == 0)
        return 1;
    switch (c) {
    case 'B': case 'b': case 'S': case 's': case 'I': case 'i':
    case 'L': case 'l': case 'p': case 'f': case 'd': case 'D':
    case 'A':
        return 1;
    default:
        return 0;
    }
}

int weft_vaargs_policy_validate(weft_vaargs_policy policy,
                                char vaargs_type,
                                int include_terminator,
                                char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (policy != WEFT_VAARGS_NONE &&
        policy != WEFT_VAARGS_NULL_TERMINATED) {
        set_error(errbuf, errlen, "vaargs_policy_validate: unknown policy %d",
                  (int)policy);
        return WEFT_ERR_INVALID;
    }
    if (include_terminator != 0 && include_terminator != 1) {
        set_error(errbuf, errlen,
                  "vaargs_policy_validate: include_terminator must be 0 or 1");
        return WEFT_ERR_INVALID;
    }
    if (!valid_vaargs_type_char(vaargs_type)) {
        set_error(errbuf, errlen,
                  "vaargs_policy_validate: invalid vaargs_type '%c'",
                  vaargs_type >= 32 && vaargs_type < 127 ? vaargs_type : '?');
        return WEFT_ERR_INVALID;
    }
    if (policy == WEFT_VAARGS_NONE) {
        if (vaargs_type != 0 || include_terminator != 0) {
            set_error(errbuf, errlen,
                      "vaargs_policy_validate: policy NONE requires zero "
                      "vaargs_type/include_terminator");
            return WEFT_ERR_INVALID;
        }
        return WEFT_OK;
    }
    if (vaargs_type == 0) {
        set_error(errbuf, errlen,
                  "vaargs_policy_validate: NULL_TERMINATED requires a "
                  "vaargs_type");
        return WEFT_ERR_INVALID;
    }
    if (vaargs_type != 'p') {
        set_error(errbuf, errlen,
                  "vaargs_policy_validate: NULL_TERMINATED only supports "
                  "vaargs_type 'p' (got '%c')",
                  vaargs_type >= 32 && vaargs_type < 127 ? vaargs_type : '?');
        return WEFT_ERR_UNSUPPORTED;
    }
    return WEFT_OK;
}

int weft_vaargs_plan_parse_policy(const char *fixed_signature,
                                  weft_vaargs_policy policy,
                                  char vaargs_type,
                                  int include_terminator,
                                  weft_vaargs_plan *out,
                                  char *errbuf, size_t errlen)
{
    weft_sig_parsed *fixed = NULL;
    int rc;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out != NULL)
        plan_zero(out);
    if (fixed_signature == NULL || out == NULL) {
        set_error(errbuf, errlen, "vaargs_plan_parse_policy: NULL argument");
        return WEFT_ERR_INVALID;
    }
    rc = weft_vaargs_policy_validate(policy, vaargs_type, include_terminator,
                                     errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    rc = weft_sig_parse(fixed_signature, &fixed, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (!fixed->is_variadic) {
        set_error(errbuf, errlen,
                  "vaargs_plan_parse_policy: signature must end in V: %s",
                  fixed_signature);
        weft_sig_free(fixed);
        return WEFT_ERR_SIGNATURE;
    }
    for (size_t ai = 0; ai < fixed->arg_count; ++ai) {
        if (fixed->args[ai].kind == WEFT_SIG_VA_LIST) {
            set_error(errbuf, errlen,
                      "vaargs_plan_parse_policy: 'A' is not valid with a V-tail policy");
            weft_sig_free(fixed);
            return WEFT_ERR_SIGNATURE;
        }
    }
    {
        weft_vaargs_plan plan;
        plan_zero(&plan);
        plan.fixed = fixed;
        plan.source = (policy == WEFT_VAARGS_NULL_TERMINATED)
                          ? WEFT_VAARGS_SOURCE_NULL_TERMINATED
                          : WEFT_VAARGS_SOURCE_NONE;
        plan.callback_arg_index = -1;
        plan.policy = policy;
        plan.vaargs_type = vaargs_type;
        plan.include_terminator = include_terminator ? 1 : 0;
        plan.named_count = fixed->arg_count;
        plan.frame_fixed_count = fixed->arg_count;
        plan.tail_is_va_list = 0;
        *out = plan;
    }
    return WEFT_OK;
}

void weft_vaargs_plan_destroy(weft_vaargs_plan *plan)
{
    if (plan == NULL)
        return;
    weft_sig_free(plan->fixed);
    weft_sig_free(plan->runtime);
    memset(plan, 0, sizeof(*plan));
}

int weft_vaargs_plan_callback_arg(const weft_vaargs_plan *plan,
                                  const weft_abi_value *fixed_args,
                                  const weft_abi_value **out_ctx,
                                  char *errbuf, size_t errlen)
{
    size_t idx;

    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_ctx != NULL)
        *out_ctx = NULL;
    if (plan == NULL || fixed_args == NULL || out_ctx == NULL) {
        set_error(errbuf, errlen, "vaargs_plan_callback_arg: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (plan->source != WEFT_VAARGS_SOURCE_CALLBACK &&
        plan->source != WEFT_VAARGS_SOURCE_CALLBACK_ARG) {
        set_error(errbuf, errlen,
                  "vaargs_plan_callback_arg: plan has no callback context");
        return WEFT_ERR_INVALID;
    }
    if (plan->named_count == 0) {
        set_error(errbuf, errlen,
                  "vaargs_plan_callback_arg: signature has no fixed arg");
        return WEFT_ERR_INVALID;
    }
    if (plan->callback_arg_index >= 0)
        idx = (size_t)plan->callback_arg_index;
    else
        idx = plan->named_count - 1u;
    if (idx >= plan->named_count) {
        set_error(errbuf, errlen,
                  "vaargs_plan_callback_arg: index %zu out of range", idx);
        return WEFT_ERR_INVALID;
    }
    *out_ctx = &fixed_args[idx];
    return WEFT_OK;
}

int weft_vaargs_plan_var_types(const weft_vaargs_plan *plan,
                               const weft_sig_type **out_types,
                               size_t *out_count,
                               char *errbuf, size_t errlen)
{
    if (errbuf != NULL && errlen > 0)
        errbuf[0] = '\0';
    if (out_types != NULL)
        *out_types = NULL;
    if (out_count != NULL)
        *out_count = 0;
    if (plan == NULL || out_types == NULL || out_count == NULL) {
        set_error(errbuf, errlen, "vaargs_plan_var_types: NULL argument");
        return WEFT_ERR_INVALID;
    }
    if (plan->source != WEFT_VAARGS_SOURCE_CALLBACK &&
        plan->source != WEFT_VAARGS_SOURCE_CALLBACK_ARG) {
        set_error(errbuf, errlen,
                  "vaargs_plan_var_types: plan has no runtime signature");
        return WEFT_ERR_INVALID;
    }
    if (plan->runtime == NULL) {
        set_error(errbuf, errlen,
                  "vaargs_plan_var_types: missing runtime signature");
        return WEFT_ERR_INVALID;
    }
    *out_types = plan->runtime->args;
    *out_count = plan->runtime->arg_count;
    return WEFT_OK;
}
