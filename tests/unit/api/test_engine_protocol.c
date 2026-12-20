/*
 * Unit tests for the shared private engine protocol header and the typed
 * engine_bridge find-owner wrapper.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "api/engine_bridge.h"
#include "weft_engine_protocol.h"

static int g_checks;
static int g_failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,  \
                    #cond);                                                    \
        }                                                                      \
    } while (0)

typedef struct mock_owner_call {
    int calls;
    int header_ok;
    int req_ok;
    int handle_ok;
    int entry_ok;
    int reserved_ok;
    int status;
    void *owner;
    uint32_t result_flags;
    int write_owner;
} mock_owner_call;

static mock_owner_call g_mock;

static int mock_dlinfo(weft_engine *e, void *handle, int req, void *arg)
{
    weft_engine_find_owner_request *r =
        (weft_engine_find_owner_request *)arg;

    (void)e;
    g_mock.calls++;
    if (arg != NULL) {
        g_mock.header_ok = weft_engine_protocol_header_valid(
            &r->header, sizeof(*r));
        g_mock.entry_ok = (r->entry == handle);
        g_mock.reserved_ok = (r->reserved == 0);
    }
    g_mock.req_ok = (req == WEFT_ENGINE_PROTOCOL_FIND_OWNER);
    g_mock.handle_ok = (handle != NULL);
    if (g_mock.status == WEFT_OK && arg != NULL && g_mock.write_owner) {
        r->owner = g_mock.owner;
        r->result_flags = g_mock.result_flags;
    }
    return g_mock.status;
}

static void reset_mock(void)
{
    memset(&g_mock, 0, sizeof(g_mock));
    g_mock.status = WEFT_OK;
    g_mock.write_owner = 1;
}

int main(void)
{
    weft_engine_fns fns;
    weft_engine *engine = (weft_engine *)(uintptr_t)&g_mock;
    const void *entry = (const void *)(uintptr_t)0x1234000u;
    void *owner = (void *)(uintptr_t)0xdeadbeefu;
    void *out = (void *)(uintptr_t)1u;
    uint32_t flags = (uint32_t)0xffffffffu;
    weft_engine_protocol_header hdr;

    /* Versioned header validation helpers and current protocol layout. */
    CHECK(offsetof(weft_engine_find_owner_request, owner) == 0);
    weft_engine_protocol_init_header(&hdr, sizeof(hdr));
    CHECK(weft_engine_protocol_header_valid(&hdr, sizeof(hdr)));
    CHECK(!weft_engine_protocol_header_valid(&hdr, sizeof(hdr) + 8));
    hdr.protocol_version = WEFT_ENGINE_PROTOCOL_VERSION + 1u;
    CHECK(!weft_engine_protocol_header_valid(&hdr, sizeof(hdr)));
    hdr.protocol_version = WEFT_ENGINE_PROTOCOL_VERSION;
    hdr.struct_size = 0;
    CHECK(!weft_engine_protocol_header_valid(&hdr, sizeof(hdr)));

    memset(&fns, 0, sizeof(fns));
    fns.dlinfo = mock_dlinfo;

    /* Argument validation. */
    reset_mock();
    CHECK(weft_engine_bridge_find_owner(NULL, engine, entry, &out) ==
          WEFT_ERR_INVALID);
    CHECK(out == NULL);
    CHECK(weft_engine_bridge_find_owner(&fns, NULL, entry, &out) ==
          WEFT_ERR_INVALID);
    CHECK(weft_engine_bridge_find_owner(&fns, engine, NULL, &out) ==
          WEFT_ERR_INVALID);
    CHECK(weft_engine_bridge_find_owner(&fns, engine, entry, NULL) ==
          WEFT_ERR_INVALID);
    flags = 0xffffffffu;
    CHECK(weft_engine_bridge_find_owner_ex(&fns, engine, entry, NULL,
                                           &flags) == WEFT_ERR_INVALID);
    CHECK(flags == 0);
    CHECK(g_mock.calls == 0);

    /* Successful typed request with result flags through the _ex wrapper. */
    reset_mock();
    g_mock.owner = owner;
    g_mock.result_flags = WEFT_ENGINE_FIND_OWNER_RESULT_RETAINED;
    out = (void *)(uintptr_t)1u;
    flags = 0;
    CHECK(weft_engine_bridge_find_owner_ex(&fns, engine, entry, &out,
                                           &flags) == WEFT_OK);
    CHECK(g_mock.calls == 1);
    CHECK(g_mock.req_ok);
    CHECK(g_mock.header_ok);
    CHECK(g_mock.entry_ok);
    CHECK(g_mock.reserved_ok);
    CHECK(g_mock.handle_ok);
    CHECK(out == owner);
    CHECK(flags == WEFT_ENGINE_FIND_OWNER_RESULT_RETAINED);

    /* Compatibility wrapper ignores result flags but still returns owner. */
    reset_mock();
    g_mock.owner = owner;
    g_mock.result_flags = WEFT_ENGINE_FIND_OWNER_RESULT_RETAINED;
    out = (void *)(uintptr_t)1u;
    CHECK(weft_engine_bridge_find_owner(&fns, engine, entry, &out) ==
          WEFT_OK);
    CHECK(g_mock.calls == 1);
    CHECK(out == owner);

    /* No-retained indication yields zero flags. */
    reset_mock();
    g_mock.owner = owner;
    out = (void *)(uintptr_t)1u;
    flags = 0xffffffffu;
    CHECK(weft_engine_bridge_find_owner_ex(&fns, engine, entry, &out,
                                           &flags) == WEFT_OK);
    CHECK(out == owner);
    CHECK(flags == 0);

    /* Engine error propagates and leaves both outputs cleared. */
    reset_mock();
    g_mock.status = WEFT_ERR_NOT_FOUND;
    out = (void *)(uintptr_t)1u;
    flags = 0xffffffffu;
    CHECK(weft_engine_bridge_find_owner_ex(&fns, engine, entry, &out,
                                           &flags) == WEFT_ERR_NOT_FOUND);
    CHECK(g_mock.calls == 1);
    CHECK(out == NULL);
    CHECK(flags == 0);

    /* Missing dlinfo hook is rejected before any call. */
    memset(&fns, 0, sizeof(fns));
    reset_mock();
    out = (void *)(uintptr_t)1u;
    flags = 0xffffffffu;
    CHECK(weft_engine_bridge_find_owner_ex(&fns, engine, entry, &out,
                                           &flags) == WEFT_ERR_INVALID);
    CHECK(out == NULL);
    CHECK(flags == 0);
    CHECK(g_mock.calls == 0);

    if (g_failures) {
        fprintf(stderr, "engine_protocol: %d/%d checks FAILED\n", g_failures,
                g_checks);
        return 1;
    }
    printf("engine_protocol: all %d checks passed\n", g_checks);
    return 0;
}
