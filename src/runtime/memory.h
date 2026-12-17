#ifndef WEFT_RUNTIME_MEMORY_H
#define WEFT_RUNTIME_MEMORY_H

/*
 * Weft runtime guest-memory boundary policy helpers (task 6.4b, internal).
 *
 * This module is pure/stateless policy logic mirrored from the box64 embedded
 * engine memory rules: it parses/represents address regions, classifies spans
 * as guest-owned / host-owned / unmapped, validates MAP_FIXED decisions and
 * formats violation diagnostics. It defines no public weft_* symbols; task
 * 6.6 and documentation can reuse it without depending on box64 internals.
 *
 * Ownership contract:
 *   - Guest allocations made through the guest allocator (including strings
 *     returned by guest APIs such as FreeStr) belong to the guest allocator
 *     and must be released with the guest free path while guest_allocator is
 *     active; host heap pointers passed to guest free are released by the host
 *     allocator only when not part of the guest heap.
 *   - Host mappings and host heap/stack/code mappings are never guest-owned.
 *   - The guest and host share one Linux address space; this boundary prevents
 *     accidental/guest MAP_FIXED, mprotect, munmap and brk operations from
 *     clobbering host mappings, but is not a security sandbox.
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>

#include "weft_types.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#define WEFT_MEMORY_MAP_FIXED_MASK (MAP_FIXED | MAP_FIXED_NOREPLACE)

/* Conventional guest-controlled address windows. The high window follows
 * box64 (0x7fff00000000 for 48-bit hosts, 0x3f00000000 otherwise); the low
 * window covers 32-bit/compat MAP_32BIT reservations above mmap_min_addr. */
#define WEFT_MEMORY_GUEST_LOW_START     0x10000ULL
#define WEFT_MEMORY_GUEST_LOW_END       0x100000000ULL
#define WEFT_MEMORY_GUEST_HIGH_START_48 0x7fff00000000ULL
#define WEFT_MEMORY_GUEST_HIGH_END_48   0x800000000000ULL
#define WEFT_MEMORY_GUEST_HIGH_START_39 0x3f00000000ULL
#define WEFT_MEMORY_GUEST_HIGH_END_39   0x8000000000ULL

typedef enum {
    WEFT_MEM_REGION_FREE = 0,
    WEFT_MEM_REGION_GUEST = 1,
    WEFT_MEM_REGION_HOST = 2
} weft_memory_region_kind;

typedef struct weft_mem_region {
    uintptr_t start;                 /* inclusive */
    uintptr_t end;                   /* exclusive */
    weft_memory_region_kind kind;
} weft_mem_region;

typedef enum {
    WEFT_MEM_SPAN_UNMAPPED = 0,
    WEFT_MEM_SPAN_GUEST = 1,
    WEFT_MEM_SPAN_HOST = 2,
    WEFT_MEM_SPAN_MIXED = 3
} weft_memory_span_kind;

typedef enum {
    WEFT_MEM_OWNER_HOST = 0,
    WEFT_MEM_OWNER_GUEST = 1,
    WEFT_MEM_OWNER_UNKNOWN = 2
} weft_memory_owner;

/* Validate addr+len (len>0, no overflow) and return exclusive end. */
int weft_memory_range_valid(uintptr_t addr, size_t len, uintptr_t *out_end,
                            char *errbuf, size_t errlen);

int weft_memory_is_page_aligned(uintptr_t addr, size_t page_size);

/* Overflow-safe overlap check; zero-length ranges never overlap. */
int weft_memory_ranges_overlap(uintptr_t a_addr, size_t a_len,
                               uintptr_t b_addr, size_t b_len);

/* True when [addr, addr+len) lies entirely in a guest window. */
int weft_memory_guest_window_contains(uintptr_t addr, size_t len,
                                      int has48bits, int is32bit);

/* Parse /proc/self/maps-like text ("start-end perms ..." lines) into HOST
 * regions. Returns WEFT_OK, WEFT_ERR_INVALID (bad args) or WEFT_ERR_NOMEM
 * (capacity exceeded; *out_count reports entries written so far). */
int weft_memory_parse_maps(const char *maps_text, weft_mem_region *out,
                           size_t cap, size_t *out_count, char *errbuf,
                           size_t errlen);

/* Classify a span against a region list. Page alignment is applied to the
 * queried span using page_size (power of two) when page_size > 1. */
weft_memory_span_kind weft_memory_classify_span(
    const weft_mem_region *regions, size_t count, uintptr_t addr, size_t len,
    size_t page_size);

/* MAP_FIXED/MAP_FIXED_NOREPLACE policy decision:
 *   - host-owned overlap -> WEFT_ERR_CONFLICT
 *   - guest-owned span -> WEFT_OK
 *   - unmapped span inside a guest window -> WEFT_OK
 *   - unmapped span outside guest windows -> WEFT_ERR_UNSUPPORTED
 *   - invalid arguments/overflow -> WEFT_ERR_INVALID
 * Non-fixed flags are accepted after range validation (the kernel will not
 * replace existing host mappings without MAP_FIXED*). */
int weft_memory_mmap_fixed_decision(
    const weft_mem_region *regions, size_t count, uintptr_t addr, size_t len,
    int flags, size_t page_size, int has48bits, int is32bit, char *errbuf,
    size_t errlen);

/* Format a readable violation line containing hex address/size and reason. */
int weft_memory_format_violation(char *buf, size_t len, uintptr_t addr,
                                 size_t size, const char *reason);

/* Ownership classification for an allocator pointer: guest free path wins
 * only when the guest allocator is active and the pointer belongs to the
 * guest heap; otherwise the host allocator owns it. */
weft_memory_owner weft_memory_allocator_owner(int guest_allocator_active,
                                              int pointer_in_guest_heap);

const char *weft_memory_span_name(weft_memory_span_kind kind);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_RUNTIME_MEMORY_H */
