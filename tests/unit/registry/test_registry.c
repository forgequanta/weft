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
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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
    weft_registry_entry_release(e);
    e = NULL;
    CHECK_RC(weft_registry_find_by_name(reg, "host_a", WEFT_REG_KIND_ANY, &e2),
             WEFT_OK);
    CHECK(e2 == out);
    weft_registry_entry_release(e2);
    e2 = NULL;

    /* Find by entry + signature; wrong signature not found. */
    CHECK_RC(weft_registry_find_by_entry(reg, fn_a(), "iFip", &e), WEFT_OK);
    CHECK(e == out);
    weft_registry_entry_release(e);
    e = NULL;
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
    weft_registry_entry_release(e2);
    e2 = NULL;

    /* Different pointer + different name + different signature is fine. */
    CHECK_RC(weft_registry_register_func(reg, fn_b(), "host_b", "vFv", &out),
             WEFT_OK);
    CHECK(out != NULL && out->entry == fn_b());

    /* Atomic created ownership flag (task 3.5 ABI-09) + unbound rollback. */
    {
        weft_reg_entry *ce = NULL;
        weft_reg_entry *ce2 = NULL;
        int created = -1;
        CHECK_RC(weft_registry_register_func_ex(reg, fn_c(), "created_fn",
                                                "iFi", &ce, &created),
                 WEFT_OK);
        CHECK(created == 1 && ce != NULL);
        CHECK_RC(weft_registry_register_func_ex(reg, fn_c(), "created_fn",
                                                "iFi", &ce2, &created),
                 WEFT_OK);
        CHECK(created == 0 && ce2 == ce);
        CHECK_RC(weft_registry_unregister_if_unbound(reg, fn_c(),
                                                     "created_fn"),
                 WEFT_OK);
        ce = NULL;
        CHECK_RC(weft_registry_register_func_ex(reg, fn_c(), "created_fn",
                                                "iFi", &ce, &created),
                 WEFT_OK);
        CHECK(created == 1 && ce != NULL);
        CHECK_RC(weft_registry_set_bridge(reg, fn_c(), "created_fn",
                                          (void *)0x1234, 0),
                 WEFT_OK);
        /* Published entries must not be rolled back by unbound-only helper. */
        CHECK_RC(weft_registry_unregister_if_unbound(reg, fn_c(),
                                                     "created_fn"),
                 WEFT_ERR_CONFLICT);
    }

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
    weft_registry_entry_release(e);
    e = NULL;
    CHECK_RC(weft_registry_find_by_name(reg, "host_data", WEFT_REG_KIND_DATA, &e),
             WEFT_OK);
    CHECK(e == out);
    weft_registry_entry_release(e);
    e = NULL;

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
    weft_registry_entry_release(e);
    e = NULL;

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
    weft_registry_entry_release(e);
    e = NULL;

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
        weft_registry_entry_release(rt);
        rt = NULL;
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
        weft_registry_entry_release(arg);
        arg = NULL;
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
        weft_registry_entry_release(pol);
        pol = NULL;
        CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                     reg, fn_a(), "va_policy", "iFiiV",
                     WEFT_VAARGS_NULL_TERMINATED, 'p', 0, NULL),
                 WEFT_ERR_CONFLICT);
        /* NULL_TERMINATED only supports 'p'; other element types are
         * rejected before the conflict/metadata comparison (task 3.3). */
        CHECK_RC(weft_registry_register_func_with_vaargs_policy(
                     reg, fn_a(), "va_policy", "iFiiV",
                     WEFT_VAARGS_NULL_TERMINATED, 'i', 1, NULL),
                 WEFT_ERR_UNSUPPORTED);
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
    weft_registry_entry_release(e);
    e = NULL;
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
    weft_registry_entry_release(e);
    e = NULL;
    CHECK_RC(weft_registry_find_by_name_ex(reg, "gone", WEFT_REG_KIND_ANY, 1, &e),
             WEFT_OK);
    CHECK(e == first);
    CHECK(e != NULL && e->valid == 0);
    weft_registry_entry_release(e);
    e = NULL;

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
    weft_registry_entry_release(e);
    e = NULL;

    /* Old tombstone token still resolves to invalid entry, not new one. */
    CHECK_RC(weft_registry_find_by_token(reg, 42, &e), WEFT_OK);
    CHECK(e == first && e->valid == 0);
    weft_registry_entry_release(e);
    e = NULL;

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
    weft_registry_entry_release(q);
    q = NULL;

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
    weft_registry_entry_release(q);
    q = NULL;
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
    weft_registry_entry_release(q);
    q = NULL;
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
    weft_registry_entry_release(e);
    e = NULL;
    CHECK_RC(weft_registry_find_by_name(reg1, "same", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e != NULL && e->entry == fn_a());
    weft_registry_entry_release(e);
    e = NULL;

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
    weft_registry_entry_release(e);
    e = NULL;
    /* Reuse reg1 after clear. */
    CHECK_RC(weft_registry_register_func(reg1, fn_a(), "two", "vFv", &out),
             WEFT_OK);
    CHECK(out != NULL && weft_registry_entry_is_valid(out) == 1);
    CHECK_RC(weft_registry_find_by_name(reg1, "two", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e == out);
    weft_registry_entry_release(e);
    e = NULL;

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
        if (q != NULL)
            weft_registry_entry_release(q);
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
        if (found != NULL)
            weft_registry_entry_release(found);
        found = NULL;
        if (weft_registry_find_by_entry(a->reg, entry, "iFi", &found) != WEFT_OK ||
            found != out) {
            a->errors++;
        }
        if (found != NULL)
            weft_registry_entry_release(found);
        /* Query a shared entry while others mutate the registry. */
        found = NULL;
        if (weft_registry_find_by_name(a->reg, "shared_fn", WEFT_REG_KIND_FUNC,
                                       &found) != WEFT_OK ||
            found == NULL || found->entry != fn_a()) {
            a->errors++;
        }
        if (found != NULL)
            weft_registry_entry_release(found);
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
        weft_registry_entry_release(q);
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
        weft_registry_entry_release(q);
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
            if (q != NULL)
                weft_registry_entry_release(q);
            total_errors++;
            break;
        }
        weft_registry_entry_release(q);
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
    weft_registry_entry_release(e);
    e = NULL;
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

/* ------------------------------------------------------------------ */
/* Task 3.1 red contract: registry entry lifetime across prune/destroy  */
/* ------------------------------------------------------------------ */

/*
 * Task 3.3 unified lifetime contract: ALL find_by_* calls (legacy names and
 * _acquire aliases) return an entry with an acquired reference. Concurrent
 * unregister+prune/destroy therefore cannot free the entry until the caller
 * calls weft_registry_entry_release(); foreach pins its whole snapshot for the
 * traversal. The probes below use the legacy find API directly (no weakening
 * to a separate variant), poison freed heap chunks to detect any premature
 * free, and validate identity fields remain intact across prune/destroy until
 * release. Under ASan/TSan the same paths run cleanly.
 */
static void *g_groom_bufs[192];
static size_t g_groom_count;

__attribute__((noinline)) static const char *entry_name_snapshot(
    const weft_reg_entry *e)
{
    const char *name;
    memcpy(&name, (const void *)&e->name, sizeof(name));
    return name;
}

__attribute__((noinline)) static const char *entry_sig_snapshot(
    const weft_reg_entry *e)
{
    const char *sig;
    memcpy(&sig, (const void *)&e->signature, sizeof(sig));
    return sig;
}

static void groom_freed_heap(void)
{
    size_t sz;

    g_groom_count = 0;
    for (sz = 8; sz <= 1024 && g_groom_count < 160; sz += 8) {
        void *p = malloc(sz);
        if (p != NULL) {
            memset(p, 0x41, sz);
            g_groom_bufs[g_groom_count++] = p;
        }
    }
    for (; sz <= 4096 && g_groom_count < 192; sz *= 2) {
        void *p = malloc(sz);
        if (p != NULL) {
            memset(p, 0x41, sz);
            g_groom_bufs[g_groom_count++] = p;
        }
    }
}

static void release_groomed_heap(void)
{
    while (g_groom_count > 0)
        free(g_groom_bufs[--g_groom_count]);
}

static uint64_t registry_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int run_child_probe(const char *name, int (*fn)(void))
{
    pid_t pid = fork();
    int status = 0;
    uint64_t deadline;
    int timed_out = 0;

    if (pid < 0) {
        fprintf(stderr, "FAIL child probe %s: fork failed\n", name);
        return 0;
    }
    if (pid == 0) {
        int rc;
        (void)setpgid(0, 0);
        alarm(20);
        rc = fn();
        _exit(rc);
    }
    (void)setpgid(pid, pid);
    deadline = registry_mono_ms() + 30000;
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid)
            break;
        if (r < 0) {
            fprintf(stderr, "FAIL child probe %s: waitpid failed\n", name);
            return 0;
        }
        if (registry_mono_ms() >= deadline) {
            timed_out = 1;
            (void)kill(-pid, SIGKILL);
            (void)kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
            break;
        }
        {
            struct timespec ts = {0, 1000000};
            nanosleep(&ts, NULL);
        }
    }
    (void)kill(-pid, SIGKILL);
    if (timed_out) {
        fprintf(stderr, "FAIL child probe %s: timed out\n", name);
        return 0;
    }
    if (WIFEXITED(status)) {
        if (WEXITSTATUS(status) != 0) {
            fprintf(stderr, "FAIL child probe %s: exit=%d\n", name,
                    WEXITSTATUS(status));
            return 0;
        }
        return 1;
    }
    if (WIFSIGNALED(status))
        fprintf(stderr, "FAIL child probe %s: signal=%d\n", name,
                WTERMSIG(status));
    else
        fprintf(stderr, "FAIL child probe %s: abnormal status=%d\n", name,
                status);
    return 0;
}

typedef struct foreach_prune_state {
    weft_registry *reg;
    const weft_reg_entry *keeper;
    const weft_reg_entry *victim;
    const char *keeper_name;
    const char *keeper_sig;
    const char *victim_name;
    const char *victim_sig;
    int visits;
    int pruned;
    int saw_keeper;
    int saw_victim;
    int ok;
} foreach_prune_state;

static int foreach_prune_visitor(const weft_reg_entry *entry, void *user)
{
    foreach_prune_state *s = (foreach_prune_state *)user;

    s->visits++;
    if (entry == s->keeper)
        s->saw_keeper = 1;
    else if (entry == s->victim)
        s->saw_victim = 1;
    if (!s->pruned) {
        size_t removed = 0;
        s->pruned = 1;
        /* Order-independent: always free the known entry that is NOT the one
         * currently being visited, so the remaining snapshot entry becomes
         * stale and must be checked on its later visit. */
        if (entry == s->keeper) {
            if (weft_registry_unregister(s->reg, fn_b(), "victim") !=
                WEFT_OK)
                s->ok = 0;
        } else if (entry == s->victim) {
            if (weft_registry_unregister(s->reg, fn_a(), "keeper") !=
                WEFT_OK)
                s->ok = 0;
        } else {
            s->ok = 0;
        }
        if (weft_registry_prune(s->reg, &removed) != WEFT_OK ||
            removed == 0)
            s->ok = 0;
        groom_freed_heap();
        return 0;
    }
    if (entry == s->keeper) {
        s->saw_keeper = 1;
        if (entry_name_snapshot(entry) != s->keeper_name ||
            entry_sig_snapshot(entry) != s->keeper_sig)
            s->ok = 0;
    } else if (entry == s->victim) {
        s->saw_victim = 1;
        if (entry_name_snapshot(entry) != s->victim_name ||
            entry_sig_snapshot(entry) != s->victim_sig)
            s->ok = 0;
    }
    return 0;
}

static int foreach_prune_child(void)
{
    weft_registry *reg = NULL;
    weft_reg_entry *victim = NULL;
    weft_reg_entry *keeper = NULL;
    foreach_prune_state s;
    int rc;

    if (weft_registry_create(&reg) != WEFT_OK || reg == NULL)
        return 1;
    if (weft_registry_register_func(reg, fn_b(), "victim", "iFi", &victim) !=
            WEFT_OK ||
        weft_registry_register_func(reg, fn_a(), "keeper", "iFi", &keeper) !=
            WEFT_OK)
        return 2;
    if (victim == NULL || keeper == NULL)
        return 3;

    memset(&s, 0, sizeof(s));
    s.reg = reg;
    s.keeper = keeper;
    s.victim = victim;
    s.keeper_name = keeper->name;
    s.keeper_sig = keeper->signature;
    s.victim_name = victim->name;
    s.victim_sig = victim->signature;
    s.ok = 1;
    rc = weft_registry_foreach(reg, 0, foreach_prune_visitor, &s);
    if (rc != WEFT_OK)
        return 40;
    if (!s.pruned)
        return 41;
    if (s.visits < 2)
        return 42;
    if (!s.saw_keeper || !s.saw_victim)
        return 43;
    if (!s.ok)
        return 44; /* stale snapshot entry fields were poisoned/changed */
    release_groomed_heap();
    weft_registry_destroy(reg);
    return 0;
}

typedef struct find_race_state {
    weft_registry *reg;
    const weft_reg_entry *entry;
    const char *saved_name;
    pthread_barrier_t *barrier;
    int mode; /* 0 = unregister+prune, 1 = destroy */
} find_race_state;

static void *find_race_freer(void *opaque)
{
    find_race_state *s = (find_race_state *)opaque;

    pthread_barrier_wait(s->barrier);
    if (s->mode == 0) {
        (void)weft_registry_unregister(s->reg, fn_a(), "target");
        (void)weft_registry_prune(s->reg, NULL);
    } else {
        weft_registry_destroy(s->reg);
    }
    groom_freed_heap();
    pthread_barrier_wait(s->barrier);
    return NULL;
}

static int find_race_child(int mode)
{
    weft_registry *reg = NULL;
    weft_reg_entry *out = NULL;
    const weft_reg_entry *found = NULL;
    pthread_barrier_t barrier;
    pthread_t th;
    find_race_state s;
    int rc = 0;

    if (weft_registry_create(&reg) != WEFT_OK || reg == NULL)
        return 11;
    if (weft_registry_register_func(reg, fn_a(), "target", "iFi", &out) !=
            WEFT_OK ||
        out == NULL)
        return 12;
    if (weft_registry_find_by_name(reg, "target", WEFT_REG_KIND_FUNC,
                                   &found) != WEFT_OK ||
        found == NULL)
        return 13;

    if (pthread_barrier_init(&barrier, NULL, 2) != 0)
        return 14;
    memset(&s, 0, sizeof(s));
    s.reg = reg;
    s.entry = found;
    s.saved_name = found->name;
    s.barrier = &barrier;
    s.mode = mode;
    if (pthread_create(&th, NULL, find_race_freer, &s) != 0)
        return 15;

    pthread_barrier_wait(&barrier);
    pthread_barrier_wait(&barrier);
    /* The other thread has retired the entry (and optionally the registry),
     * but our acquired reference must keep the identity fields intact. */
    if (entry_name_snapshot(found) != s.saved_name)
        rc = 20; /* stale entry pointer was freed/poisoned */
    weft_registry_entry_release(found);
    pthread_join(th, NULL);
    pthread_barrier_destroy(&barrier);
    release_groomed_heap();
    if (mode == 0)
        weft_registry_destroy(reg);
    return rc;
}

static int find_prune_child(void) { return find_race_child(0); }
static int find_destroy_child(void) { return find_race_child(1); }

typedef struct foreach_destroy_state {
    weft_registry *reg;
    const char *first_name;
    const char *second_name;
    int visits;
    int destroyed;
    int ok;
} foreach_destroy_state;

static int foreach_destroy_visitor(const weft_reg_entry *entry, void *user)
{
    foreach_destroy_state *s = (foreach_destroy_state *)user;

    s->visits++;
    if (!s->destroyed) {
        s->destroyed = 1;
        /* Destroying the registry from a foreach visitor must not invalidate
         * the snapshot entries still owned by the traversal. */
        weft_registry_destroy(s->reg);
        return 0;
    }
    if (s->visits == 2) {
        if (entry == NULL || entry->name == NULL ||
            (strcmp(entry->name, s->first_name) != 0 &&
             strcmp(entry->name, s->second_name) != 0) ||
            entry->signature == NULL ||
            strcmp(entry->signature, "iFi") != 0)
            s->ok = 0;
    }
    return 0;
}

static void test_entry_acquire_release_contract(void)
{
    weft_registry *reg = NULL;
    weft_reg_entry *out = NULL;
    const weft_reg_entry *e = NULL;
    size_t removed = 0;

    /* Unified acquire/release contract: legacy find_by_* returns a pinned
     * entry that stays valid across unregister + prune until released. */
    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "life", "iFi", &out),
             WEFT_OK);
    CHECK_RC(weft_registry_find_by_name(reg, "life", WEFT_REG_KIND_FUNC, &e),
             WEFT_OK);
    CHECK(e == out);
    CHECK_RC(weft_registry_unregister(reg, fn_a(), "life"), WEFT_OK);
    CHECK_RC(weft_registry_prune(reg, &removed), WEFT_OK);
    CHECK(removed == 1);
    if (e != NULL) {
        CHECK(strcmp(e->name, "life") == 0);
        CHECK(e->signature != NULL && strcmp(e->signature, "iFi") == 0);
        CHECK(e->parsed != NULL);
        CHECK(weft_registry_entry_is_valid(e) == 0);
        weft_registry_entry_release(e);
        e = NULL;
    }
    CHECK_RC(weft_registry_find_by_name(reg, "life", WEFT_REG_KIND_ANY, &e),
             WEFT_ERR_NOT_FOUND);
    CHECK(e == NULL);

    /* foreach snapshot survives destroy called inside the visitor. */
    {
        weft_registry *r2 = NULL;
        weft_reg_entry *o1 = NULL;
        weft_reg_entry *o2 = NULL;
        foreach_destroy_state s;

        CHECK_RC(weft_registry_create(&r2), WEFT_OK);
        if (r2 != NULL) {
            CHECK_RC(weft_registry_register_func(r2, fn_a(), "one", "iFi", &o1),
                     WEFT_OK);
            CHECK_RC(weft_registry_register_func(r2, fn_b(), "two", "iFi", &o2),
                     WEFT_OK);
            memset(&s, 0, sizeof(s));
            s.reg = r2;
            s.first_name = "one";
            s.second_name = "two";
            s.ok = 1;
            CHECK_RC(weft_registry_foreach(r2, 0, foreach_destroy_visitor, &s),
                     WEFT_OK);
            CHECK(s.destroyed == 1 && s.visits == 2 && s.ok == 1);
        }
    }
    weft_registry_destroy(reg);
}

static void test_entry_lifetime_prune_and_destroy(void)
{
    CHECK(run_child_probe("foreach_prune", foreach_prune_child));
    CHECK(run_child_probe("find_prune", find_prune_child));
    CHECK(run_child_probe("find_destroy", find_destroy_child));
    test_entry_acquire_release_contract();
}

static void test_token_reservation_out_of_order(void)
{
    weft_registry *reg = NULL;
    weft_reg_entry *ea = NULL;
    weft_reg_entry *eb = NULL;
    weft_reg_entry *ec = NULL;
    uint32_t t1 = 0, t2 = 0, t3 = 0, t4 = 0;

    CHECK_RC(weft_registry_create(&reg), WEFT_OK);
    if (reg == NULL)
        return;
    CHECK_RC(weft_registry_register_func(reg, fn_a(), "res_a", "vFv", &ea),
             WEFT_OK);
    CHECK_RC(weft_registry_register_func(reg, fn_b(), "res_b", "iFi", &eb),
             WEFT_OK);
    CHECK_RC(weft_registry_reserve_token(reg, &t1), WEFT_OK);
    CHECK_RC(weft_registry_reserve_token(reg, &t2), WEFT_OK);
    CHECK(t1 != 0 && t2 > t1);

    /* Publish the later reservation first; the earlier reserved token must
     * still be accepted out of order (concurrent registration race). */
    CHECK_RC(weft_registry_set_bridge(reg, fn_b(), "res_b", (void *)0x200, t2),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, fn_a(), "res_a", (void *)0x100, t1),
             WEFT_OK);
    CHECK(atomic_load(&ea->token) == t1);
    CHECK(atomic_load(&eb->token) == t2);

    /* A released reservation spends the token permanently: it can never be
     * reused by a later explicit set_bridge. */
    CHECK_RC(weft_registry_reserve_token(reg, &t3), WEFT_OK);
    weft_registry_release_token(reg, t3);
    CHECK_RC(weft_registry_register_func(reg, fn_c(), "res_c", "iFi", &ec),
             WEFT_OK);
    CHECK_RC(weft_registry_set_bridge(reg, fn_c(), "res_c", (void *)0x300, t3),
             WEFT_ERR_CONFLICT);
    CHECK_RC(weft_registry_reserve_token(reg, &t4), WEFT_OK);
    CHECK(t4 > t3);
    CHECK_RC(weft_registry_set_bridge(reg, fn_c(), "res_c", (void *)0x300, t4),
             WEFT_OK);
    CHECK(atomic_load(&ec->token) == t4);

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
    test_entry_lifetime_prune_and_destroy();
    test_token_reservation_out_of_order();

    if (g_fail != 0) {
        fprintf(stderr, "registry tests: %d passed, %d failed\n", g_pass, g_fail);
        return 1;
    }
    printf("registry tests: %d passed, %d failed\n", g_pass, g_fail);
    return 0;
}
