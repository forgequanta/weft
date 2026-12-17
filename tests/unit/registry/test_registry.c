/* Unit tests for the Weft hostfunc/hostdata registry (task 4.1, TDD).
 *
 * Covers:
 *   - hostfunc register/find-by-name/find-by-entry, duplicate reuse,
 *     same-pointer/different-signature and same-name conflicts
 *   - hostdata registration, namespace isolation and non-callable kind
 *   - callback and vaargs registration metadata round-trip
 *   - unregister semantics (active lookups fail, tombstone stays valid=0,
 *     bridge/token not freed, re-registration under same name works)
 *   - invalid arguments (NULL/empty names, bad signatures, NULL data addr)
 *   - concurrent register/find/unregister across 8 threads
 *   - registry lifecycle: create/destroy/clear/reuse, explicit handles
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "registry/weft_registry.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (cond) {                                                        \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #cond);                                                \
        }                                                                  \
    } while (0)

#define CHECK_RC(expr, expected)                                           \
    do {                                                                   \
        int _rc = (expr);                                                  \
        if (_rc == (expected)) {                                           \
            g_pass++;                                                      \
        } else {                                                           \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s = %d, expected %d\n",          \
                    __FILE__, __LINE__, #expr, _rc, (expected));           \
        }                                                                  \
    } while (0)

static int dummy_fn_a(void) { return 1; }
static int dummy_fn_b(void) { return 2; }
static int dummy_fn_c(void) { return 4; }
static int dummy_fn_d(void) { return 5; }
static int dummy_cb_sig(void) { return 3; }

static void *fn_a(void) { return (void *)&dummy_fn_a; }
static void *fn_b(void) { return (void *)&dummy_fn_b; }
static void *fn_c(void) { return (void *)&dummy_fn_c; }
static void *fn_d(void) { return (void *)&dummy_fn_d; }

/* ------------------------------------------------------------------ */
static void test_register_find_reuse_conflict(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *e = NULL;
    const weft_reg_entry *e2 = NULL;
    const weft_reg_entry *first = NULL;
    weft_reg_entry *out = NULL;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    CHECK(reg != NULL);
    if (reg == NULL)
        return;

    /* Basic registration and lookup. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "host_a", "iFip", &out),
             WEFT_OK);
    first = out;
    CHECK(out != NULL);
    CHECK(out->kind == WEFT_REG_KIND_FUNC);
    CHECK(out->entry == fn_a());
    CHECK(out->valid == 1);
    CHECK(out->signature != NULL && strcmp(out->signature, "iFip") == 0);
    CHECK(out->parsed != NULL && out->parsed->arg_count == 2);

    CHECK_RC(weft_registry_find_by_name(reg, "host_a", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e == out);
    CHECK(e != NULL && e->entry == fn_a());
    CHECK_RC(weft_registry_find_by_name(reg, "host_a", WEFT_REG_KIND_ANY, &e2),
             WEFT_OK);
    CHECK(e2 == out);

    /* Find by entry + signature; wrong signature not found. */
    CHECK_RC(weft_registry_find_by_entry(reg, fn_a(), "iFip", &e), WEFT_OK);
    CHECK(e == out);
    CHECK_RC(weft_registry_find_by_entry(reg, fn_a(), "vFv", &e),
             WEFT_ERR_NOT_FOUND);
    CHECK(e == NULL);

    /* Same name + same signature + same entry reuses. */
    out = NULL;
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "host_a", "iFip", &out),
             WEFT_OK);
    CHECK(out == first);
    /* Reuse with out omitted is also allowed. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "host_a", "iFip", NULL),
             WEFT_OK);

    /* Same pointer, different signature => conflict. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "host_a_alias", "vFv", NULL),
             WEFT_ERR_CONFLICT);
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "host_a", "iFi", NULL),
             WEFT_ERR_CONFLICT);

    /* Same name, different entry => conflict. */
    CHECK_RC(weft_registry_register_func(reg, fn_b(), "host_a", "iFip", NULL),
             WEFT_ERR_CONFLICT);
    /* Same name, different signature (same entry) => conflict. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "host_a", "iFi", NULL),
             WEFT_ERR_CONFLICT);
    /* Same name, different signature + different entry => conflict. */
    CHECK_RC(weft_registry_register_func(reg, fn_b(), "host_a", "vFv", NULL),
             WEFT_ERR_CONFLICT);

    /* Same entry + same signature under a different name is an alias. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "host_a_alias", "iFip", &out),
             WEFT_OK);
    CHECK(out != NULL && out != e);
    CHECK(out->entry == fn_a());
    CHECK(strcmp(out->name, "host_a_alias") == 0);

    /* Both alias names resolve independently. */
    CHECK_RC(weft_registry_find_by_name(reg, "host_a", WEFT_REG_KIND_FUNC, &e2),
             WEFT_OK);
    CHECK(e2 != out);

    /* Different pointer + different name + different signature is fine. */
    CHECK_RC(weft_registry_register_func(reg, fn_b(), "host_b", "vFv", &out),
             WEFT_OK);
    CHECK(out != NULL && out->entry == fn_b());

    weft_registry_destroy(reg);
}

/* ------------------------------------------------------------------ */
static void test_hostdata_isolation(void)
{
    weft_registry *reg = NULL;
    static int host_var = 42;
    const weft_reg_entry *e = NULL;
    weft_reg_entry *out = NULL;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    CHECK_RC(weft_registry_register_hostdata(reg, &host_var, "host_data", &out),
             WEFT_OK);
    CHECK(out != NULL);
    CHECK(out->kind == WEFT_REG_KIND_DATA);
    CHECK(out->entry == (const void *)&host_var);
    CHECK(out->valid == 1);
    CHECK(out->signature == NULL);
    CHECK(out->parsed == NULL);

    /* Lookup by name works, exposing kind DATA. */
    CHECK_RC(weft_registry_find_by_name(reg, "host_data", WEFT_REG_KIND_ANY, &e),
             WEFT_OK);
    CHECK(e == out);
    CHECK(e->kind == WEFT_REG_KIND_DATA);
    CHECK_RC(weft_registry_find_by_name(reg, "host_data", WEFT_REG_KIND_DATA, &e),
             WEFT_OK);
    CHECK(e == out);

    /* Not callable: function lookup must fail explicitly, never return OK. */
    e = NULL;
    CHECK_RC(weft_registry_find_by_name(reg, "host_data", WEFT_REG_KIND_FUNC, &e),
             WEFT_ERR_CONFLICT);
    CHECK(e == NULL);

    /* hostdata names and hostfunc names share a namespace. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "host_data", "vFv", NULL),
             WEFT_ERR_CONFLICT);
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "host_fn", "vFv", &out),
             WEFT_OK);
    CHECK_RC(weft_registry_register_hostdata(reg, &host_var, "host_fn", NULL),
             WEFT_ERR_CONFLICT);
    CHECK_RC(weft_registry_find_by_name(reg, "host_fn", WEFT_REG_KIND_DATA, &e),
             WEFT_ERR_CONFLICT);

    /* Same hostdata addr/name reuses; same name diff addr conflicts. */
    out = NULL;
    CHECK_RC(weft_registry_register_hostdata(reg, &host_var, "host_data", &out),
             WEFT_OK);
    CHECK(out != NULL && out->kind == WEFT_REG_KIND_DATA);
    {
        static int other_var = 7;
        CHECK_RC(weft_registry_register_hostdata(reg, &other_var, "host_data", NULL),
                 WEFT_ERR_CONFLICT);
        /* Same addr, different name => alias allowed. */
        CHECK_RC(weft_registry_register_hostdata(reg, &host_var, "host_data_alias",
                                                 &out),
                 WEFT_OK);
        CHECK(out != NULL && out->entry == (const void *)&host_var);
    }

    weft_registry_destroy(reg);
}

/* ------------------------------------------------------------------ */
static void test_callback_vaargs_metadata(void)
{
    weft_registry *reg = NULL;
    weft_reg_entry *out = NULL;
    const weft_reg_entry *e = NULL;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* Runtime-signature callback metadata. */
    CHECK_RC(weft_registry_register_func_with_callback(
                 reg, fn_a(), "va_runtime", "iFiiV", (const void *)&dummy_cb_sig,
                 "vFpp", &out),
             WEFT_OK);
    CHECK(out != NULL);
    CHECK(out->callback_mode == WEFT_REG_CALLBACK_SIGNATURE);
    CHECK(out->c_entry == (const void *)&dummy_cb_sig);
    CHECK(out->c_signature != NULL && strcmp(out->c_signature, "vFpp") == 0);
    CHECK(out->c_parsed != NULL);
    CHECK(out->callback_arg_index == -1);
    CHECK(out->parsed != NULL && out->parsed->is_variadic == 1);

    CHECK_RC(weft_registry_find_by_name(reg, "va_runtime", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e == out);
    CHECK(e != NULL && e->callback_mode == WEFT_REG_CALLBACK_SIGNATURE);
    CHECK(e != NULL && strcmp(e->c_signature, "vFpp") == 0);

    /* Callback-arg metadata. */
    CHECK_RC(weft_registry_register_func_with_callback_arg(
                 reg, fn_b(), "va_arg", "iFppppA", (const void *)&dummy_cb_sig,
                 "vFpp", 2, &out),
             WEFT_OK);
    CHECK(out != NULL);
    CHECK(out->callback_mode == WEFT_REG_CALLBACK_ARG);
    CHECK(out->c_entry == (const void *)&dummy_cb_sig);
    CHECK(out->c_signature != NULL && strcmp(out->c_signature, "vFpp") == 0);
    CHECK(out->callback_arg_index == 2);

    /* Negative callback index rejected. */
    CHECK_RC(weft_registry_register_func_with_callback_arg(
                 reg, fn_b(), "va_arg_bad", "iFppppA",
                 (const void *)&dummy_cb_sig, "vFpp", -1, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, "va_arg_bad", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);

    /* NULL c_entry / bad c_signature rejected. */
    CHECK_RC(weft_registry_register_func_with_callback(
                 reg, fn_b(), "va_bad_cb", "iFiiV", NULL, "vFpp", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func_with_callback(
                 reg, fn_b(), "va_bad_cb", "iFiiV",
                 (const void *)&dummy_cb_sig, "not_a_sig", NULL),
             WEFT_ERR_SIGNATURE);
    CHECK_RC(weft_registry_find_by_name(reg, "va_bad_cb", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);

    /* Vaargs policy metadata round-trip. */
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_a(), "va_policy", "iFiiV", WEFT_VAARGS_NULL_TERMINATED,
                 'p', 1, &out),
             WEFT_OK);
    CHECK(out != NULL);
    CHECK(out->vaargs_policy == WEFT_VAARGS_NULL_TERMINATED);
    CHECK(out->vaargs_type == 'p');
    CHECK(out->include_terminator == 1);
    CHECK(out->callback_mode == WEFT_REG_CALLBACK_NONE);
    CHECK(out->parsed != NULL && out->parsed->is_variadic == 1);

    CHECK_RC(weft_registry_find_by_name(reg, "va_policy", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e == out);
    CHECK(e != NULL && e->vaargs_policy == WEFT_VAARGS_NULL_TERMINATED);
    CHECK(e != NULL && e->vaargs_type == 'p');
    CHECK(e != NULL && e->include_terminator == 1);

    /* Invalid policy / vaargs type rejected. */
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_b(), "va_policy_bad", "iFiiV",
                 (weft_vaargs_policy)99, 'p', 0, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_b(), "va_policy_bad", "iFiiV",
                 WEFT_VAARGS_NULL_TERMINATED, 'Z', 0, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, "va_policy_bad", WEFT_REG_KIND_ANY,
                                        &e),
             WEFT_ERR_NOT_FOUND);

    /* callback_arg validation: index must be in [0, arg_count) and the fixed
     * signature must be va-capable (V tail or trailing A). */
    CHECK_RC(weft_registry_register_func_with_callback_arg(
                 reg, fn_c(), "va_arg_oob", "iFppppA",
                 (const void *)&dummy_cb_sig, "vFpp", 5, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func_with_callback_arg(
                 reg, fn_c(), "va_arg_v_oob", "iFiiV",
                 (const void *)&dummy_cb_sig, "vFpp", 2, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func_with_callback_arg(
                 reg, fn_c(), "va_arg_nova", "vFpp",
                 (const void *)&dummy_cb_sig, "vFpp", 0, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, "va_arg_oob", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_find_by_name(reg, "va_arg_nova", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    /* Boundary index (last arg) on a V signature is valid. */
    CHECK_RC(weft_registry_register_func_with_callback_arg(
                 reg, fn_c(), "va_arg_v_ok", "iFiV",
                 (const void *)&dummy_cb_sig, "vFpp", 0, &out),
             WEFT_OK);
    CHECK(out != NULL && out->callback_arg_index == 0);
    /* c_signature must be vFpp-style (void return, two pointer args). */
    CHECK_RC(weft_registry_register_func_with_callback(
                 reg, fn_a(), "va_cb_iFiii", "iFiiV",
                 (const void *)&dummy_cb_sig, "iFiii", &out),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, "va_cb_iFiii",
                                        WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);

    /* vaargs policy validation. */
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_c(), "va_bad_none_type", "iFiiV", WEFT_VAARGS_NONE,
                 'p', 0, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_c(), "va_bad_none_term", "iFiiV", WEFT_VAARGS_NONE,
                 0, 1, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_c(), "va_bad_nova", "iFii",
                 WEFT_VAARGS_NULL_TERMINATED, 'p', 0, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_c(), "va_bad_zero_type", "iFiiV",
                 WEFT_VAARGS_NULL_TERMINATED, 0, 0, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_c(), "va_bad_term", "iFiiV",
                 WEFT_VAARGS_NULL_TERMINATED, 'p', 2, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, "va_bad_zero_type",
                                        WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    /* NULL_TERMINATED policy requires a V-tail variadic signature; a
     * trailing A va_list signature is rejected at registration. */
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_d(), "va_policy_a", "iFppppA",
                 WEFT_VAARGS_NULL_TERMINATED, 'p', 0, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, "va_policy_a",
                                        WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                 reg, fn_d(), "va_policy_v", "iFppppV",
                 WEFT_VAARGS_NULL_TERMINATED, 'p', 0, &out),
             WEFT_OK);
    CHECK(out != NULL && out->include_terminator == 0);

    /* Metadata symmetry on repeat registration: identical metadata reuses;
     * anything else (different metadata, adding metadata to a plain entry,
     * or omitting metadata on a metadata-bearing entry) conflicts. */
    {
        const weft_reg_entry *rt = NULL;
        const weft_reg_entry *arg = NULL;
        const weft_reg_entry *pol = NULL;
        const weft_reg_entry *plain = NULL;
        weft_reg_entry *again = NULL;

        CHECK_RC(weft_registry_find_by_name(reg, "va_runtime",
                                            WEFT_REG_KIND_FUNC, &rt),
                 WEFT_OK);
        CHECK(rt != NULL);
        CHECK_RC(weft_registry_register_func_with_callback(
                     reg, fn_a(), "va_runtime", "iFiiV",
                     (const void *)&dummy_cb_sig, "vFpp", &again),
                 WEFT_OK);
        CHECK(again == rt);
        CHECK_RC(weft_registry_register_func(reg, fn_a(), "va_runtime",
                                             "iFiiV", NULL),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_registry_register_func_with_callback(
                     reg, fn_a(), "va_runtime", "iFiiV",
                     (const void *)&dummy_cb_sig, "vFv", NULL),
                 WEFT_ERR_INVALID);
        CHECK_RC(weft_registry_register_func_with_callback(
                     reg, fn_a(), "va_runtime", "iFiiV",
                     (const void *)&dummy_fn_c, "vFpp", NULL),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_registry_register_func_with_callback_arg(
                     reg, fn_a(), "va_runtime", "iFiiV",
                     (const void *)&dummy_cb_sig, "vFpp", 0, NULL),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                     reg, fn_a(), "va_runtime", "iFiiV",
                     WEFT_VAARGS_NULL_TERMINATED, 'p', 0, NULL),
                 WEFT_ERR_CONFLICT);

        CHECK_RC(weft_registry_find_by_name(reg, "va_arg",
                                            WEFT_REG_KIND_FUNC, &arg),
                 WEFT_OK);
        CHECK_RC(weft_registry_register_func_with_callback_arg(
                     reg, fn_b(), "va_arg", "iFppppA",
                     (const void *)&dummy_cb_sig, "vFpp", 2, &again),
                 WEFT_OK);
        CHECK(again == arg);
        CHECK_RC(weft_registry_register_func_with_callback_arg(
                     reg, fn_b(), "va_arg", "iFppppA",
                     (const void *)&dummy_cb_sig, "vFpp", 3, NULL),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_registry_register_func(reg, fn_b(), "va_arg",
                                             "iFppppA", NULL),
                 WEFT_ERR_CONFLICT);

        CHECK_RC(weft_registry_find_by_name(reg, "va_policy",
                                            WEFT_REG_KIND_FUNC, &pol),
                 WEFT_OK);
        CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                     reg, fn_a(), "va_policy", "iFiiV",
                     WEFT_VAARGS_NULL_TERMINATED, 'p', 1, &again),
                 WEFT_OK);
        CHECK(again == pol);
        CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                     reg, fn_a(), "va_policy", "iFiiV",
                     WEFT_VAARGS_NULL_TERMINATED, 'p', 0, NULL),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                     reg, fn_a(), "va_policy", "iFiiV",
                     WEFT_VAARGS_NULL_TERMINATED, 'i', 1, NULL),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                     reg, fn_a(), "va_policy", "iFiiV",
                     WEFT_VAARGS_NONE, 0, 0, NULL),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_registry_register_func(reg, fn_a(), "va_policy",
                                             "iFiiV", NULL),
                 WEFT_ERR_CONFLICT);

        /* Plain entry cannot gain metadata later. */
        CHECK_RC(weft_registry_register_func(reg, fn_a(), "plain_va",
                                             "iFiiV", &again),
                 WEFT_OK);
        plain = again;
        CHECK_RC(weft_registry_register_func(reg, fn_a(), "plain_va",
                                             "iFiiV", &again),
                 WEFT_OK);
        CHECK(again == plain);
        CHECK_RC(weft_registry_register_func_with_callback(
                     reg, fn_a(), "plain_va", "iFiiV",
                     (const void *)&dummy_cb_sig, "vFpp", NULL),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_registry_register_func_with_callback_arg(
                     reg, fn_a(), "plain_va", "iFiiV",
                     (const void *)&dummy_cb_sig, "vFpp", 0, NULL),
                 WEFT_ERR_CONFLICT);
        CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                     reg, fn_a(), "plain_va", "iFiiV",
                     WEFT_VAARGS_NULL_TERMINATED, 'p', 0, NULL),
                 WEFT_ERR_CONFLICT);
    }

    weft_registry_destroy(reg);
}

/* ------------------------------------------------------------------ */
static void test_invalid_arguments(void)
{
    weft_registry *reg = NULL;
    const weft_reg_entry *e = NULL;
    weft_reg_entry *out = NULL;
    static int data = 1;

    CHECK_RC(weft_registry_create(NULL), WEFT_ERR_INVALID);
    weft_registry_destroy(NULL); /* must be a no-op */

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* NULL / empty name, NULL entry, NULL signature. */
    CHECK_RC(weft_registry_register_func(NULL, fn_a(), "x", "vFv", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func(reg, NULL, "x", "vFv", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func(reg, fn_a(), NULL, "vFv", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "", "vFv", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "x", NULL, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "x", "", NULL),
             WEFT_ERR_INVALID);

    /* Malformed / unsupported signatures are rejected via weft_sig_parse. */
    CHECK(weft_registry_register_func(reg, fn_a(), "bad_sig1", "i", NULL) < 0);
    CHECK(weft_registry_register_func(reg, fn_a(), "bad_sig2", "iF!", NULL) < 0);
    CHECK(weft_registry_register_func(reg, fn_a(), "bad_sig2b", "iF0", NULL) < 0);
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "bad_sig3", "C1Fi", NULL),
             WEFT_ERR_UNSUPPORTED);
    CHECK(weft_registry_register_func(reg, fn_a(), "bad_sig4", "ZZZ", NULL) < 0);
    CHECK_RC(weft_registry_find_by_name(reg, "bad_sig1", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_find_by_name(reg, "bad_sig3", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_find_by_entry(reg, fn_a(), NULL, &e),
             WEFT_ERR_NOT_FOUND);

    /* Hostdata: NULL addr or NULL/empty name rejected and not written. */
    CHECK_RC(weft_registry_register_hostdata(NULL, &data, "d", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_hostdata(reg, NULL, "d", &out),
             WEFT_ERR_INVALID);
    CHECK(out == NULL);
    CHECK_RC(weft_registry_register_hostdata(reg, &data, NULL, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_register_hostdata(reg, &data, "", NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, "d", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);

    /* Find APIs reject NULL registry/name, and report NULL out invalid. */
    CHECK_RC(weft_registry_find_by_name(NULL, "x", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, NULL, WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, "", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_name(reg, "missing", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_find_by_name(reg, "missing", WEFT_REG_KIND_ANY, NULL),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_entry(NULL, fn_a(), NULL, &e),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_entry(reg, NULL, NULL, &e),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_find_by_entry(reg, fn_a(), NULL, NULL),
             WEFT_ERR_INVALID);

    /* Unregister invalid / not-found. */
    CHECK_RC(weft_registry_unregister(reg, fn_a(), "missing"),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_unregister(reg, NULL, "missing"),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_unregister(reg, fn_a(), NULL), WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_unregister(reg, fn_a(), ""), WEFT_ERR_INVALID);

    /* Registry still usable after all rejected operations. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "ok", "vFv", &out),
             WEFT_OK);
    CHECK(out != NULL);

    weft_registry_destroy(reg);
}

/* ------------------------------------------------------------------ */
static void test_unregister_tombstone(void)
{
    weft_registry *reg = NULL;
    weft_reg_entry *first = NULL;
    weft_reg_entry *second = NULL;
    const weft_reg_entry *e = NULL;
    int v = 99;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    CHECK_RC(weft_registry_register_func(reg, fn_a(), "gone", "iFi", &first),
             WEFT_OK);
    CHECK(first != NULL);
    if (first == NULL) {
        weft_registry_destroy(reg);
        return;
    }

    /* Attach bridge/token and verify lookup by token. */
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "gone", (void *)&v, 42),
             WEFT_OK);
    CHECK(first->guest_bridge == (void *)&v);
    CHECK(first->token == 42);
    CHECK_RC(weft_registry_find_by_token(reg, 42, &e), WEFT_OK);
    CHECK(e == first);
    CHECK(weft_registry_entry_is_valid(first) == 1);
    /* Duplicate token is a conflict. */
    CHECK_RC(weft_registry_register_func(reg, fn_b(), "other", "vFv", &second),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, fn_b(), "other", (void *)&v, 42),
             WEFT_ERR_CONFLICT);
    CHECK(second->token == 0);
    /* Unregistering with wrong entry or name fails and changes nothing. */
    CHECK_RC(weft_registry_unregister(reg, fn_b(), "gone"),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_unregister(reg, fn_a(), "other"),
             WEFT_ERR_NOT_FOUND);
    CHECK(weft_registry_entry_is_valid(first) == 1);

    /* Unregister by entry + name. */
    CHECK_RC(weft_registry_unregister(reg, fn_a(), "gone"), WEFT_OK);

    /* Active lookup no longer returns the entry. */
    CHECK_RC(weft_registry_find_by_name(reg, "gone", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    CHECK(e == NULL);
    CHECK_RC(weft_registry_find_by_entry(reg, fn_a(), "iFi", &e),
             WEFT_ERR_NOT_FOUND);

    /* Tombstone is retained with valid == 0; bridge/token untouched. */
    CHECK(weft_registry_entry_is_valid(first) == 0);
    CHECK(first->valid == 0);
    CHECK(first->guest_bridge == (void *)&v);
    CHECK(first->token == 42);
    CHECK_RC(weft_registry_find_by_token(reg, 42, &e), WEFT_OK);
    CHECK(e == first);
    CHECK(weft_registry_entry_is_valid(e) == 0);
    CHECK_RC(weft_registry_find_by_name_ex(reg, "gone", WEFT_REG_KIND_ANY, 1, &e),
             WEFT_OK);
    CHECK(e == first);
    CHECK(e != NULL && e->valid == 0);

    /* Double unregister reports not found. */
    CHECK_RC(weft_registry_unregister(reg, fn_a(), "gone"),
             WEFT_ERR_NOT_FOUND);

    /* Re-registering the same name works and creates a fresh active entry. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "gone", "iFi", &second),
             WEFT_OK);
    CHECK(second != NULL && second != first);
    CHECK(weft_registry_entry_is_valid(second) == 1);
    CHECK(weft_registry_entry_is_valid(first) == 0);
    CHECK_RC(weft_registry_find_by_name(reg, "gone", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e == second);

    /* Old tombstone token still resolves to invalid entry, not new one. */
    CHECK_RC(weft_registry_find_by_token(reg, 42, &e), WEFT_OK);
    CHECK(e == first && e->valid == 0);

    /* Old tombstones do not trigger signature conflicts on reuse. */
    CHECK_RC(weft_registry_unregister(reg, fn_a(), "gone"), WEFT_OK);
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "gone", "vFv", &second),
             WEFT_OK);
    CHECK(second != NULL);

    /* Hostdata unregister path also works. */
    {
        static int dat = 5;
        weft_reg_entry *de = NULL;
        CHECK_RC(weft_registry_register_hostdata(reg, &dat, "dat", &de), WEFT_OK);
        CHECK_RC(weft_registry_unregister(reg, &dat, "dat"), WEFT_OK);
        CHECK(de != NULL && weft_registry_entry_is_valid(de) == 0);
        CHECK_RC(weft_registry_find_by_name(reg, "dat", WEFT_REG_KIND_ANY, &e),
                 WEFT_ERR_NOT_FOUND);
    }

    weft_registry_destroy(reg);
}

/* ------------------------------------------------------------------ */
static void test_bridge_token_lifecycle(void)
{
    weft_registry *reg = NULL;
    weft_reg_entry *e1 = NULL;
    weft_reg_entry *e2 = NULL;
    weft_reg_entry *e3 = NULL;
    weft_reg_entry *e4 = NULL;
    weft_reg_entry *e5 = NULL;
    const weft_reg_entry *q = NULL;
    static int v1 = 1, v2 = 2, v3 = 3;
    uint32_t t1, t2, t3, t4, t5;
    size_t removed = 99;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    /* Auto token allocation is monotonic and starts non-zero. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "tok_a", "vFv", &e1),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "tok_a", (void *)&v1, 0),
             WEFT_OK);
    t1 = atomic_load(&e1->token);
    CHECK(t1 != 0);
    CHECK(atomic_load(&e1->guest_bridge) == (void *)&v1);

    /* Write-once binding: identical repeat is idempotent. */
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "tok_a", (void *)&v1, 0),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "tok_a", (void *)&v1, t1),
             WEFT_OK);
    CHECK(atomic_load(&e1->token) == t1);
    CHECK(atomic_load(&e1->guest_bridge) == (void *)&v1);

    /* Different bridge or changed token is rejected, fields unchanged. */
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "tok_a", (void *)&v2, 0),
             WEFT_ERR_CONFLICT);
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "tok_a", (void *)&v1, t1 + 5),
             WEFT_ERR_CONFLICT);
    CHECK(atomic_load(&e1->token) == t1);
    CHECK(atomic_load(&e1->guest_bridge) == (void *)&v1);
    CHECK_RC(weft_registry_clear_bridge(reg, fn_a(), "tok_a"),
             WEFT_ERR_CONFLICT);
    CHECK(atomic_load(&e1->guest_bridge) == (void *)&v1);
    CHECK_RC(weft_registry_find_by_token(reg, t1, &q), WEFT_OK);
    CHECK(q == e1 && weft_registry_entry_is_valid(q) == 1);

    /* Next auto token strictly increases. */
    CHECK_RC(weft_registry_register_func(reg, fn_b(), "tok_b", "vFv", &e2),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, fn_b(), "tok_b", (void *)&v2, 0),
             WEFT_OK);
    t2 = atomic_load(&e2->token);
    CHECK(t2 > t1);

    /* Tombstone remains visible by token with valid==0. */
    CHECK_RC(weft_registry_unregister(reg, fn_a(), "tok_a"), WEFT_OK);
    CHECK_RC(weft_registry_find_by_token(reg, t1, &q), WEFT_OK);
    CHECK(q == e1 && weft_registry_entry_is_valid(q) == 0);
    CHECK(atomic_load(&e1->guest_bridge) == (void *)&v1);

    /* prune reclaims tombstones; old token now safely returns NOT_FOUND. */
    CHECK_RC(weft_registry_prune(NULL, &removed), WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_prune(reg, &removed), WEFT_OK);
    CHECK(removed == 1);
    CHECK_RC(weft_registry_find_by_token(reg, t1, &q), WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_find_by_name_ex(reg, "tok_a", WEFT_REG_KIND_ANY, 1,
                                           &q),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_find_by_name(reg, "tok_b", WEFT_REG_KIND_FUNC, &q),
             WEFT_OK);
    CHECK(q == e2);
    CHECK_RC(weft_registry_prune(reg, NULL), WEFT_OK); /* nothing to remove */

    /* Auto tokens continue monotonically after prune (no tombstone reuse). */
    CHECK_RC(weft_registry_register_func(reg, fn_c(), "tok_c", "vFv", &e3),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, fn_c(), "tok_c", (void *)&v3, 0),
             WEFT_OK);
    t3 = atomic_load(&e3->token);
    CHECK(t3 > t2);
    CHECK(t3 != t1);
    CHECK_RC(weft_registry_find_by_token(reg, t1, &q), WEFT_ERR_NOT_FOUND);

    /* Stale explicit token (pruned tombstone's token) is rejected; a fresh
     * explicit token works and advances the monotonic high-water mark. */
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "tok_d", "vFv", &e4),
             WEFT_OK);
    CHECK_RC(weft_registry_clear_bridge(reg, fn_a(), "tok_d"), WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "tok_d", (void *)&v1, t1),
             WEFT_ERR_CONFLICT);
    CHECK(atomic_load(&e4->token) == 0);
    CHECK(atomic_load(&e4->guest_bridge) == NULL);
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "tok_d", (void *)&v1,
                                      t3 + 100),
             WEFT_OK);
    t4 = atomic_load(&e4->token);
    CHECK(t4 == t3 + 100);
    CHECK_RC(weft_registry_register_func(reg, fn_b(), "tok_e", "vFv", &e5),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, fn_b(), "tok_e", (void *)&v2, 0),
             WEFT_OK);
    t5 = atomic_load(&e5->token);
    CHECK(t5 > t4);

    weft_registry_destroy(reg);
}

static int count_visitor(const weft_reg_entry *entry, void *user)
{
    int *count = (int *)user;
    (void)entry;
    (*count)++;
    return 0;
}

static void test_lifecycle_foreach(void)
{
    weft_registry *reg1 = NULL;
    weft_registry *reg2 = NULL;
    weft_reg_entry *out = NULL;
    const weft_reg_entry *e = NULL;
    int count = 0;

    CHECK_RC(weft_registry_create(&reg1), WEFT_OK);
    CHECK_RC(weft_registry_create(&reg2), WEFT_OK);
    if (reg1 == NULL || reg2 == NULL) {
        weft_registry_destroy(reg1);
        weft_registry_destroy(reg2);
        return;
    }

    /* Explicit handles are isolated: same name can live in both. */
    CHECK_RC(weft_registry_register_func(reg1, fn_a(), "same", "vFv", &out),
             WEFT_OK);
    CHECK_RC(weft_registry_find_by_name(reg2, "same", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    CHECK_RC(weft_registry_register_func(reg2, fn_b(), "same", "vFv", NULL),
             WEFT_OK);
    CHECK_RC(weft_registry_find_by_name(reg2, "same", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e != NULL && e->entry == fn_b());
    CHECK_RC(weft_registry_find_by_name(reg1, "same", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e != NULL && e->entry == fn_a());

    /* foreach visits active entries only unless include_invalid. */
    CHECK_RC(weft_registry_register_func(reg1, fn_b(), "two", "iFi", NULL),
             WEFT_OK);
    count = 0;
    CHECK_RC(weft_registry_foreach(reg1, 0, count_visitor, &count), WEFT_OK);
    CHECK(count == 2);
    CHECK_RC(weft_registry_unregister(reg1, fn_a(), "same"), WEFT_OK);
    count = 0;
    CHECK_RC(weft_registry_foreach(reg1, 0, count_visitor, &count), WEFT_OK);
    CHECK(count == 1);
    count = 0;
    CHECK_RC(weft_registry_foreach(reg1, 1, count_visitor, &count), WEFT_OK);
    CHECK(count == 2);
    CHECK_RC(weft_registry_foreach(NULL, 0, count_visitor, &count),
             WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_foreach(reg1, 0, NULL, &count), WEFT_ERR_INVALID);

    /* clear(): all active entries stop resolving, registry reusable. */
    CHECK_RC(weft_registry_clear(NULL), WEFT_ERR_INVALID);
    CHECK_RC(weft_registry_clear(reg1), WEFT_OK);
    CHECK_RC(weft_registry_find_by_name(reg1, "two", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    count = 0;
    CHECK_RC(weft_registry_foreach(reg1, 0, count_visitor, &count), WEFT_OK);
    CHECK(count == 0);
    /* clear() retains tombstones for safety; prune() reclaims them. */
    count = 0;
    CHECK_RC(weft_registry_foreach(reg1, 1, count_visitor, &count), WEFT_OK);
    CHECK(count == 2);
    {
        size_t removed = 0;
        CHECK_RC(weft_registry_prune(reg1, &removed), WEFT_OK);
        CHECK(removed == 2);
        count = 0;
        CHECK_RC(weft_registry_foreach(reg1, 1, count_visitor, &count),
                 WEFT_OK);
        CHECK(count == 0);
    }
    /* reg2 untouched by reg1 clear. */
    CHECK_RC(weft_registry_find_by_name(reg2, "same", WEFT_REG_KIND_ANY, &e),
             WEFT_OK);
    /* Reuse reg1 after clear. */
    CHECK_RC(weft_registry_register_func(reg1, fn_a(), "two", "vFv", &out),
             WEFT_OK);
    CHECK(out != NULL && weft_registry_entry_is_valid(out) == 1);
    CHECK_RC(weft_registry_find_by_name(reg1, "two", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e == out);

    weft_registry_destroy(reg1);
    weft_registry_destroy(reg2);

    /* A destroyed registry handle can be recreated without stale state. */
    reg1 = NULL;
    CHECK_RC(weft_registry_create(&reg1), WEFT_OK);
    if (reg1 != NULL) {
        CHECK_RC(weft_registry_find_by_name(reg1, "same", WEFT_REG_KIND_ANY, &e),
                 WEFT_ERR_NOT_FOUND);
        CHECK_RC(weft_registry_register_func(reg1, fn_a(), "same", "vFv", &out),
                 WEFT_OK);
        weft_registry_destroy(reg1);
    }
}

/* ------------------------------------------------------------------ */
#define CONC_THREADS 8
#define CONC_ITERS   150

typedef struct {
    weft_registry *reg;
    int tid;
    pthread_barrier_t *barrier;
    int errors;
} conc_arg;

static void *conc_worker(void *arg)
{
    conc_arg *a = (conc_arg *)arg;
    char name[64];
    char name2[64];
    int i;

    /* Every thread races to register the same shared function. */
    pthread_barrier_wait(a->barrier);
    {
        weft_reg_entry *e = NULL;
        int rc = weft_registry_register_func(a->reg, fn_a(), "shared_fn", "iFii",
                                            &e);
        if (rc != WEFT_OK || e == NULL)
            a->errors++;
    }
    pthread_barrier_wait(a->barrier);
    {
        const weft_reg_entry *q = NULL;
        if (weft_registry_find_by_name(a->reg, "shared_fn", WEFT_REG_KIND_FUNC,
                                       &q) != WEFT_OK ||
            q == NULL || q->entry != fn_a())
            a->errors++;
    }

    for (i = 0; i < CONC_ITERS; i++) {
        const weft_reg_entry *found = NULL;
        weft_reg_entry *out = NULL;
        void *entry = (void *)(uintptr_t)(0x10000 + (uintptr_t)a->tid * 1000 + i);
        void *entry2 = (void *)(uintptr_t)(0x800000 + (uintptr_t)a->tid * 1000 + i);

        snprintf(name, sizeof(name), "t%d_%d", a->tid, i);
        snprintf(name2, sizeof(name2), "u%d_%d", a->tid, i);

        if (weft_registry_register_func(a->reg, entry, name, "iFi", &out) != WEFT_OK ||
            out == NULL || out->entry != entry) {
            a->errors++;
            continue;
        }
        /* Query own entry by name and by entry. */
        if (weft_registry_find_by_name(a->reg, name, WEFT_REG_KIND_FUNC,
                                       &found) != WEFT_OK ||
            found != out) {
            a->errors++;
        }
        found = NULL;
        if (weft_registry_find_by_entry(a->reg, entry, "iFi", &found) != WEFT_OK ||
            found != out) {
            a->errors++;
        }
        /* Query a shared entry while others mutate the registry. */
        found = NULL;
        if (weft_registry_find_by_name(a->reg, "shared_fn", WEFT_REG_KIND_FUNC,
                                       &found) != WEFT_OK ||
            found == NULL || found->entry != fn_a()) {
            a->errors++;
        }
        /* Register and unregister a second symbol. */
        if (weft_registry_register_func(a->reg, entry2, name2, "vFv", NULL) != WEFT_OK)
            a->errors++;
        if (weft_registry_unregister(a->reg, entry2, name2) != WEFT_OK)
            a->errors++;
        found = NULL;
        if (weft_registry_find_by_name(a->reg, name2, WEFT_REG_KIND_ANY,
                                       &found) != WEFT_ERR_NOT_FOUND)
            a->errors++;
        /* Unregister own primary entry. */
        if (weft_registry_unregister(a->reg, entry, name) != WEFT_OK)
            a->errors++;
        found = NULL;
        if (weft_registry_find_by_name(a->reg, name, WEFT_REG_KIND_ANY,
                                       &found) != WEFT_ERR_NOT_FOUND)
            a->errors++;
    }

    pthread_barrier_wait(a->barrier);
    return NULL;
}

typedef struct {
    weft_registry *reg;
    pthread_barrier_t *barrier;
    const weft_reg_entry *entry;
    void *bridge;
    uint32_t token;
    int errors;
} bridge_reader_arg;

#define BRIDGE_READERS 4
#define BRIDGE_LOOPS   3000

static void *bridge_reader(void *arg)
{
    bridge_reader_arg *a = (bridge_reader_arg *)arg;
    int i;

    pthread_barrier_wait(a->barrier); /* A: start */
    pthread_barrier_wait(a->barrier); /* B: set_bridge done */
    for (i = 0; i < BRIDGE_LOOPS; i++) {
        const weft_reg_entry *q = NULL;
        int rc = weft_registry_find_by_token(a->reg, a->token, &q);
        if (rc != WEFT_OK) {
            a->errors++;
            continue;
        }
        if (q != a->entry ||
            atomic_load(&q->guest_bridge) != a->bridge ||
            atomic_load(&q->token) != a->token ||
            atomic_load(&q->valid) != 1)
            a->errors++;
    }
    pthread_barrier_wait(a->barrier); /* C: active reads done */
    pthread_barrier_wait(a->barrier); /* D: unregister done */
    for (i = 0; i < BRIDGE_LOOPS; i++) {
        const weft_reg_entry *q = NULL;
        int rc = weft_registry_find_by_token(a->reg, a->token, &q);
        if (rc != WEFT_OK) {
            a->errors++;
            continue;
        }
        /* Fields stay immutable in the tombstone; only valid flips to 0. */
        if (q != a->entry ||
            atomic_load(&q->guest_bridge) != a->bridge ||
            atomic_load(&q->token) != a->token ||
            atomic_load(&q->valid) != 0)
            a->errors++;
    }
    pthread_barrier_wait(a->barrier); /* E: done */
    return NULL;
}

static void test_concurrent_bridge_token(void)
{
    weft_registry *reg = NULL;
    weft_reg_entry *out = NULL;
    pthread_t readers[BRIDGE_READERS];
    bridge_reader_arg args[BRIDGE_READERS];
    pthread_barrier_t barrier;
    static int marker = 123;
    int i;
    int total_errors = 0;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "cbridge", "iFi", &out),
             WEFT_OK);
    if (out == NULL) {
        weft_registry_destroy(reg);
        return;
    }

    pthread_barrier_init(&barrier, NULL, BRIDGE_READERS + 1);
    for (i = 0; i < BRIDGE_READERS; i++) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].reg = reg;
        args[i].barrier = &barrier;
        args[i].entry = out;
        args[i].bridge = (void *)&marker;
        args[i].token = 777;
    }
    for (i = 0; i < BRIDGE_READERS; i++)
        pthread_create(&readers[i], NULL, bridge_reader, &args[i]);

    pthread_barrier_wait(&barrier); /* A */
    /* set_bridge races against find_by_token readers. */
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "cbridge", (void *)&marker,
                                      777),
             WEFT_OK);
    pthread_barrier_wait(&barrier); /* B */
    pthread_barrier_wait(&barrier); /* C */
    CHECK_RC(weft_registry_unregister(reg, fn_a(), "cbridge"), WEFT_OK);
    pthread_barrier_wait(&barrier); /* D */
    pthread_barrier_wait(&barrier); /* E */

    for (i = 0; i < BRIDGE_READERS; i++) {
        pthread_join(readers[i], NULL);
        total_errors += args[i].errors;
    }
    pthread_barrier_destroy(&barrier);
    CHECK(total_errors == 0);

    weft_registry_destroy(reg);
}

static void test_concurrency(void)
{
    weft_registry *reg = NULL;
    pthread_t threads[CONC_THREADS];
    conc_arg args[CONC_THREADS];
    pthread_barrier_t barrier;
    const weft_reg_entry *shared = NULL;
    const weft_reg_entry *e = NULL;
    int i;
    int total_errors = 0;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;

    pthread_barrier_init(&barrier, NULL, CONC_THREADS);
    for (i = 0; i < CONC_THREADS; i++) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].reg = reg;
        args[i].tid = i;
        args[i].barrier = &barrier;
    }
    for (i = 0; i < CONC_THREADS; i++)
        pthread_create(&threads[i], NULL, conc_worker, &args[i]);

    /* Main thread concurrently queries the shared entry during the storm. */
    for (i = 0; i < 2000; i++) {
        const weft_reg_entry *q = NULL;
        int rc = weft_registry_find_by_name(reg, "shared_fn", WEFT_REG_KIND_FUNC,
                                            &q);
        if (rc == WEFT_ERR_NOT_FOUND)
            continue; /* allowed before the first registrant lands */
        if (rc != WEFT_OK || q == NULL || q->entry != fn_a()) {
            total_errors++;
            break;
        }
    }

    for (i = 0; i < CONC_THREADS; i++) {
        pthread_join(threads[i], NULL);
        total_errors += args[i].errors;
    }
    pthread_barrier_destroy(&barrier);

    CHECK(total_errors == 0);
    CHECK_RC(weft_registry_find_by_name(reg, "shared_fn", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e != NULL && e->entry == fn_a());
    shared = e;
    /* Everything else was unregistered, so only the shared entry remains. */
    {
        int count = 0;
        CHECK_RC(weft_registry_foreach(reg, 0, count_visitor, &count), WEFT_OK);
        CHECK(count == 1);
    }
    CHECK_RC(weft_registry_unregister(reg, fn_a(), "shared_fn"), WEFT_OK);
    CHECK(weft_registry_entry_is_valid(shared) == 0);
    CHECK_RC(weft_registry_find_by_name(reg, "shared_fn", WEFT_REG_KIND_FUNC, &e),
             WEFT_ERR_NOT_FOUND);

    weft_registry_destroy(reg);
}

int main(void)
{
    test_register_find_reuse_conflict();
    test_hostdata_isolation();
    test_callback_vaargs_metadata();
    test_invalid_arguments();
    test_unregister_tombstone();
    test_bridge_token_lifecycle();
    test_lifecycle_foreach();
    test_concurrent_bridge_token();
    test_concurrency();

    if (g_fail != 0) {
        fprintf(stderr, "registry tests: %d passed, %d failed\n", g_pass, g_fail);
        return 1;
    }
    printf("registry tests: %d passed, %d failed\n", g_pass, g_fail);
    return 0;
}
