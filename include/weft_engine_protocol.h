#ifndef WEFT_ENGINE_PROTOCOL_H
#define WEFT_ENGINE_PROTOCOL_H

/*
 * Private protocol between libweft.so and libweft-engine.so.
 *
 * This header is shared by both libraries but is NOT part of the public
 * libweft ABI. Internal control requests must use the typed request
 * structures defined here and validate their versioned header instead of
 * scattering ad-hoc integer request codes and duplicate payload structs.
 *
 * libweft.so and libweft-engine.so MUST be built from the same Weft version /
 * protocol revision and deployed together (deterministic $ORIGIN packaging).
 * Mixed-build combinations (old root + new engine or vice versa) are NOT
 * supported: protocol_version and struct_size are used to reject mismatched
 * peers deterministically, not to provide backward/forward compatibility.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bump whenever a private request layout changes incompatibly. Every request
 * carries protocol_version together with struct_size so either side can reject
 * mismatched peers deterministically. */
#define WEFT_ENGINE_PROTOCOL_VERSION 2u

typedef struct weft_engine_protocol_header {
    uint32_t struct_size;
    uint32_t protocol_version;
} weft_engine_protocol_header;

/* Internal requests passed as the `req` argument of weft_engine_dlinfo().
 * Standard libc requests such as RTLD_DI_LINKMAP keep their public value;
 * private requests live in a separate range. */
typedef enum weft_engine_protocol_request {
    /* Typed find-owner request for the current protocol version; payload is
     * weft_engine_find_owner_request and peers must use matching layout. */
    WEFT_ENGINE_PROTOCOL_FIND_OWNER = 0x57454605
} weft_engine_protocol_request;

static inline void weft_engine_protocol_init_header(
    weft_engine_protocol_header *header, size_t request_size)
{
    header->struct_size = (uint32_t)request_size;
    header->protocol_version = WEFT_ENGINE_PROTOCOL_VERSION;
}

static inline int weft_engine_protocol_header_valid(
    const weft_engine_protocol_header *header, size_t expected_size)
{
    return header != NULL &&
           header->struct_size == (uint32_t)expected_size &&
           header->protocol_version == WEFT_ENGINE_PROTOCOL_VERSION;
}

/* Result flag for weft_engine_find_owner_request.result_flags: the entry's
 * library mapping remains loaded in the engine due to NODELETE/GNU_UNIQUE or
 * shared dependency retention even though the owner handle may no longer have
 * any active root reference. */
#define WEFT_ENGINE_FIND_OWNER_RESULT_RETAINED 0x1u

/* Resolve the dlopen handle that owns an entry address.
 *
 * `owner` remains the first field for a stable layout within the current
 * protocol version. Engines must validate `header` (protocol_version and
 * struct_size matching this full structure) before reading `entry` or writing
 * `owner`/`result_flags`. `result_flags` reports
 * WEFT_ENGINE_FIND_OWNER_RESULT_* bits; a zero value means no special
 * retention indication. Mixed protocol/engine versions are not supported. */
typedef struct weft_engine_find_owner_request {
    void *owner;
    const void *entry;
    weft_engine_protocol_header header;
    uint32_t result_flags;
    uint32_t reserved;
} weft_engine_find_owner_request;

#ifdef __cplusplus
}
#endif

#endif /* WEFT_ENGINE_PROTOCOL_H */
