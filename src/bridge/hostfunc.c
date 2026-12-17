/* Hostfunc registration / lookup / bridge token helpers (task 4.2).
 *
 * Thin integration layer over weft_registry (4.1) and the callback
 * dispatcher (callback.c). It uses a mock bridge pointer for unit tests and
 * exposes explicit bridge/token registration hooks so task 4.5 can connect
 * box64 AddBridge+addAlternate without touching box64 here.
 */
#include "bridge/weft_bridge.h"

#include <stdint.h>

/* Mock bridge placeholder: registry only requires a non-NULL write-once
 * pointer; unit tests dispatch by token and task 4.5 supplies a real bridge. */
static void *mock_bridge_for(const void *entry)
{
    return (void *)(uintptr_t)entry;
}

static int bind_mock_bridge(weft_registry *reg, const void *entry,
                            const char *name)
{
    return weft_registry_set_bridge(reg, entry, name, mock_bridge_for(entry),
                                    0);
}

/* Bind the mock bridge; if this was a newly-created entry and binding fails,
 * roll the registration back so failed registrations have no visible state. */
static int bind_mock_bridge_rollback(weft_registry *reg, const void *entry,
                                     const char *name, int existed)
{
    int rc = bind_mock_bridge(reg, entry, name);
    if (rc != WEFT_OK && !existed)
        (void)weft_registry_unregister(reg, entry, name);
    return rc;
}

int weft_hostfunc_register(weft_registry *reg, const void *entry,
                           const char *name, const char *signature,
                           const weft_reg_entry **out)
{
    weft_reg_entry *e = NULL;
    int rc;
    int existed = 0;

    if (out != NULL)
        *out = NULL;
    {
        const weft_reg_entry *prev = NULL;
        existed = weft_registry_find_by_name(reg, name, WEFT_REG_KIND_ANY,
                                             &prev) == WEFT_OK;
    }
    rc = weft_registry_register_func(reg, entry, name, signature, &e);
    if (rc != WEFT_OK)
        return rc;
    rc = bind_mock_bridge_rollback(reg, entry, name, existed);
    if (rc != WEFT_OK)
        return rc;
    if (out != NULL)
        *out = e;
    return WEFT_OK;
}

int weft_hostfunc_register_with_callback(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    const weft_reg_entry **out)
{
    weft_reg_entry *e = NULL;
    int rc;
    int existed = 0;

    if (out != NULL)
        *out = NULL;
    {
        const weft_reg_entry *prev = NULL;
        existed = weft_registry_find_by_name(reg, name, WEFT_REG_KIND_ANY,
                                             &prev) == WEFT_OK;
    }
    rc = weft_registry_register_func_with_callback(
        reg, entry, name, signature, c_entry, c_signature, &e);
    if (rc != WEFT_OK)
        return rc;
    rc = bind_mock_bridge_rollback(reg, entry, name, existed);
    if (rc != WEFT_OK)
        return rc;
    if (out != NULL)
        *out = e;
    return WEFT_OK;
}

int weft_hostfunc_register_with_callback_arg(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, const void *c_entry, const char *c_signature,
    int callback_arg_index, const weft_reg_entry **out)
{
    weft_reg_entry *e = NULL;
    int rc;
    int existed = 0;

    if (out != NULL)
        *out = NULL;
    {
        const weft_reg_entry *prev = NULL;
        existed = weft_registry_find_by_name(reg, name, WEFT_REG_KIND_ANY,
                                             &prev) == WEFT_OK;
    }
    rc = weft_registry_register_func_with_callback_arg(
        reg, entry, name, signature, c_entry, c_signature, callback_arg_index,
        &e);
    if (rc != WEFT_OK)
        return rc;
    rc = bind_mock_bridge_rollback(reg, entry, name, existed);
    if (rc != WEFT_OK)
        return rc;
    if (out != NULL)
        *out = e;
    return WEFT_OK;
}

int weft_hostfunc_register_with_vaargs_policy(
    weft_registry *reg, const void *entry, const char *name,
    const char *signature, weft_vaargs_policy policy, char vaargs_type,
    int include_terminator, const weft_reg_entry **out)
{
    weft_reg_entry *e = NULL;
    int rc;
    int existed = 0;

    if (out != NULL)
        *out = NULL;
    {
        const weft_reg_entry *prev = NULL;
        existed = weft_registry_find_by_name(reg, name, WEFT_REG_KIND_ANY,
                                             &prev) == WEFT_OK;
    }
    rc = weft_registry_register_func_with_vaargs_policy(
        reg, entry, name, signature, policy, vaargs_type, include_terminator,
        &e);
    if (rc != WEFT_OK)
        return rc;
    /* Policy-only metadata has no callback c_entry; binding a token still
     * makes it visible to symbol resolution/dispatch diagnostics. */
    rc = bind_mock_bridge_rollback(reg, entry, name, existed);
    if (rc != WEFT_OK)
        return rc;
    if (out != NULL)
        *out = e;
    return WEFT_OK;
}

int weft_hostfunc_register_bridge(weft_registry *reg, const void *entry,
                                  const char *name, const char *signature,
                                  void *guest_bridge, uint32_t token,
                                  const weft_reg_entry **out)
{
    weft_reg_entry *e = NULL;
    int rc;
    int existed = 0;

    if (out != NULL)
        *out = NULL;
    {
        const weft_reg_entry *prev = NULL;
        existed = weft_registry_find_by_name(reg, name, WEFT_REG_KIND_ANY,
                                             &prev) == WEFT_OK;
    }
    rc = weft_registry_register_func(reg, entry, name, signature, &e);
    if (rc != WEFT_OK)
        return rc;
    if (guest_bridge != NULL) {
        rc = weft_registry_set_bridge(reg, entry, name, guest_bridge, token);
        if (rc != WEFT_OK) {
            if (!existed)
                (void)weft_registry_unregister(reg, entry, name);
            return rc;
        }
    }
    if (out != NULL)
        *out = e;
    return WEFT_OK;
}

int weft_hostfunc_bind_bridge(weft_registry *reg, const void *entry,
                              const char *name, void *guest_bridge,
                              uint32_t token)
{
    return weft_registry_set_bridge(reg, entry, name, guest_bridge, token);
}

int weft_hostfunc_unregister(weft_registry *reg, const void *entry,
                             const char *name)
{
    return weft_registry_unregister(reg, entry, name);
}

int weft_hostfunc_find_by_name(weft_registry *reg, const char *name,
                               weft_reg_kind kind,
                               const weft_reg_entry **out)
{
    return weft_registry_find_by_name(reg, name, kind, out);
}

int weft_hostfunc_find_by_token(weft_registry *reg, uint32_t token,
                                const weft_reg_entry **out)
{
    return weft_registry_find_by_token(reg, token, out);
}

int weft_hostfunc_dispatch(weft_registry *reg, uint32_t token,
                           const weft_bridge_frame *in, weft_bridge_frame *out,
                           char *errbuf, size_t errlen)
{
    return weft_bridge_dispatch_frame(reg, token, in, out, errbuf, errlen);
}
