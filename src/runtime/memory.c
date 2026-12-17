#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/memory.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_error(char *errbuf, size_t errlen, const char *fmt, ...)
{
    va_list ap;
    if (!errbuf || errlen == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(errbuf, errlen, fmt, ap);
    va_end(ap);
    errbuf[errlen - 1] = '\0';
}

static int valid_page_size(size_t page_size)
{
    return page_size != 0 && (page_size & (page_size - 1u)) == 0;
}

int weft_memory_range_valid(uintptr_t addr, size_t len, uintptr_t *out_end,
                            char *errbuf, size_t errlen)
{
    if (errbuf && errlen)
        errbuf[0] = '\0';
    if (len == 0) {
        set_error(errbuf, errlen, "memory range length is zero");
        return WEFT_ERR_INVALID;
    }
    if (len > (size_t)(UINTPTR_MAX - addr)) {
        set_error(errbuf, errlen,
                  "memory range 0x%llx + 0x%zx overflows address space",
                  (unsigned long long)addr, len);
        return WEFT_ERR_INVALID;
    }
    if (out_end)
        *out_end = addr + len;
    return WEFT_OK;
}

int weft_memory_is_page_aligned(uintptr_t addr, size_t page_size)
{
    if (!valid_page_size(page_size))
        return 0;
    return (addr & (uintptr_t)(page_size - 1u)) == 0;
}

int weft_memory_ranges_overlap(uintptr_t a_addr, size_t a_len,
                               uintptr_t b_addr, size_t b_len)
{
    uintptr_t a_end, b_end;
    if (a_len == 0 || b_len == 0)
        return 0;
    if (a_len > (size_t)(UINTPTR_MAX - a_addr) ||
        b_len > (size_t)(UINTPTR_MAX - b_addr))
        return 0;
    a_end = a_addr + a_len;
    b_end = b_addr + b_len;
    return a_addr < b_end && b_addr < a_end;
}

int weft_memory_guest_window_contains(uintptr_t addr, size_t len,
                                      int has48bits, int is32bit)
{
    uintptr_t end;
    int in_low, in_high;
    if (len == 0 || len > (size_t)(UINTPTR_MAX - addr))
        return 0;
    end = addr + len;
    in_low = addr >= (uintptr_t)WEFT_MEMORY_GUEST_LOW_START &&
             end <= (uintptr_t)WEFT_MEMORY_GUEST_LOW_END;
    if (is32bit)
        return in_low;
    if (has48bits)
        in_high = addr >= (uintptr_t)WEFT_MEMORY_GUEST_HIGH_START_48 &&
                  end <= (uintptr_t)WEFT_MEMORY_GUEST_HIGH_END_48;
    else
        in_high = addr >= (uintptr_t)WEFT_MEMORY_GUEST_HIGH_START_39 &&
                  end <= (uintptr_t)WEFT_MEMORY_GUEST_HIGH_END_39;
    return in_low || in_high;
}

static int parse_hex_token(const char **pp, uintptr_t *out)
{
    const char *p = *pp;
    char *end = NULL;
    unsigned long long v;
    if (!p || !*p)
        return 0;
    if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') ||
          (*p >= 'A' && *p <= 'F')))
        return 0;
    v = strtoull(p, &end, 16);
    if (end == p)
        return 0;
    *pp = end;
    *out = (uintptr_t)v;
    return 1;
}

int weft_memory_parse_maps(const char *maps_text, weft_mem_region *out,
                           size_t cap, size_t *out_count, char *errbuf,
                           size_t errlen)
{
    const char *p;
    size_t n = 0;

    if (errbuf && errlen)
        errbuf[0] = '\0';
    if (!out_count || (cap > 0 && !out)) {
        set_error(errbuf, errlen, "invalid parse_maps arguments");
        return WEFT_ERR_INVALID;
    }
    *out_count = 0;
    if (!maps_text)
        return WEFT_ERR_INVALID;

    p = maps_text;
    while (*p) {
        const char *line_end = strchr(p, '\n');
        const char *q = p;
        uintptr_t start = 0, end = 0;

        if (!line_end)
            line_end = p + strlen(p);
        if (parse_hex_token(&q, &start) && q < line_end && *q == '-') {
            q++;
            if (parse_hex_token(&q, &end) && start < end) {
                if (n >= cap) {
                    *out_count = n;
                    set_error(errbuf, errlen,
                              "maps region capacity %zu exceeded", cap);
                    return WEFT_ERR_NOMEM;
                }
                out[n].start = start;
                out[n].end = end;
                out[n].kind = WEFT_MEM_REGION_HOST;
                n++;
            }
        }
        p = (*line_end == '\n') ? line_end + 1 : line_end;
    }
    *out_count = n;
    return WEFT_OK;
}

struct span_scan {
    int has_guest;
    int has_host;
    uintptr_t guest_covered;
    uintptr_t host_covered;
};

static void align_query_span(uintptr_t *start, uintptr_t *end,
                             size_t page_size)
{
    if (page_size <= 1)
        return;
    *start &= ~(uintptr_t)(page_size - 1u);
    if (*end <= UINTPTR_MAX - (page_size - 1u))
        *end = (*end + page_size - 1u) & ~(uintptr_t)(page_size - 1u);
}

static void scan_span(const weft_mem_region *regions, size_t count,
                      uintptr_t start, uintptr_t end, size_t page_size,
                      struct span_scan *scan)
{
    memset(scan, 0, sizeof(*scan));
    align_query_span(&start, &end, page_size);
    if (!regions || count == 0 || start >= end)
        return;
    for (size_t i = 0; i < count; i++) {
        uintptr_t rs = regions[i].start;
        uintptr_t re = regions[i].end;
        uintptr_t os, oe;
        if (rs >= re || re <= start || rs >= end)
            continue;
        os = rs > start ? rs : start;
        oe = re < end ? re : end;
        if (oe <= os)
            continue;
        if (regions[i].kind == WEFT_MEM_REGION_GUEST) {
            scan->has_guest = 1;
            scan->guest_covered += (uintptr_t)(oe - os);
        } else if (regions[i].kind == WEFT_MEM_REGION_HOST) {
            scan->has_host = 1;
            scan->host_covered += (uintptr_t)(oe - os);
        }
    }
    /* Clamp conservatively if the region list had overlapping entries. */
    if (scan->guest_covered > (uintptr_t)(end - start))
        scan->guest_covered = (uintptr_t)(end - start);
    if (scan->host_covered > (uintptr_t)(end - start))
        scan->host_covered = (uintptr_t)(end - start);
}

weft_memory_span_kind weft_memory_classify_span(
    const weft_mem_region *regions, size_t count, uintptr_t addr, size_t len,
    size_t page_size)
{
    struct span_scan scan;
    uintptr_t end;
    if (len == 0 || len > (size_t)(UINTPTR_MAX - addr))
        return WEFT_MEM_SPAN_UNMAPPED;
    if (!valid_page_size(page_size))
        page_size = 4096;
    end = addr + len;
    scan_span(regions, count, addr, end, page_size, &scan);
    if (scan.has_guest && scan.has_host)
        return WEFT_MEM_SPAN_MIXED;
    if (scan.has_host)
        return WEFT_MEM_SPAN_HOST;
    if (scan.has_guest)
        return WEFT_MEM_SPAN_GUEST;
    return WEFT_MEM_SPAN_UNMAPPED;
}

int weft_memory_mmap_fixed_decision(
    const weft_mem_region *regions, size_t count, uintptr_t addr, size_t len,
    int flags, size_t page_size, int has48bits, int is32bit, char *errbuf,
    size_t errlen)
{
    uintptr_t end, start, aligned_end;
    struct span_scan scan;
    uintptr_t span_len;
    int rc;

    if (errbuf && errlen)
        errbuf[0] = '\0';
    if (!valid_page_size(page_size)) {
        set_error(errbuf, errlen,
                  "invalid page_size %zu (expected power of two)", page_size);
        return WEFT_ERR_INVALID;
    }
    rc = weft_memory_range_valid(addr, len, &end, errbuf, errlen);
    if (rc != WEFT_OK)
        return rc;
    if (!(flags & WEFT_MEMORY_MAP_FIXED_MASK))
        return WEFT_OK;

    start = addr & ~(uintptr_t)(page_size - 1u);
    if (end > UINTPTR_MAX - (page_size - 1u)) {
        set_error(errbuf, errlen, "aligned MAP_FIXED range overflows");
        return WEFT_ERR_INVALID;
    }
    aligned_end = (end + page_size - 1u) & ~(uintptr_t)(page_size - 1u);
    span_len = aligned_end - start;

    scan_span(regions, count, start, aligned_end, page_size, &scan);
    if (scan.has_host) {
        set_error(errbuf, errlen,
                  "MAP_FIXED at 0x%llx size 0x%zx conflicts with a "
                  "host-owned mapping",
                  (unsigned long long)start, (size_t)span_len);
        return WEFT_ERR_CONFLICT;
    }
    if (scan.has_guest && scan.guest_covered >= span_len)
        return WEFT_OK;
    /* No host overlap: either untouched guest-owned fusion or unmapped pages
     * are only permitted inside a conventional guest address window. */
    if (!weft_memory_guest_window_contains(start, (size_t)span_len, has48bits,
                                           is32bit)) {
        set_error(errbuf, errlen,
                  "MAP_FIXED at 0x%llx size 0x%zx is outside the guest "
                  "address region",
                  (unsigned long long)start, (size_t)span_len);
        return WEFT_ERR_UNSUPPORTED;
    }
    return WEFT_OK;
}

int weft_memory_format_violation(char *buf, size_t len, uintptr_t addr,
                                 size_t size, const char *reason)
{
    int n;
    if (!buf || len == 0 || !reason)
        return WEFT_ERR_INVALID;
    n = snprintf(buf, len,
                 "weft-memory: violation at 0x%llx size 0x%zx: %s",
                 (unsigned long long)addr, size, reason);
    if (n < 0)
        return WEFT_ERR_IO;
    buf[len - 1] = '\0';
    return WEFT_OK;
}

weft_memory_owner weft_memory_allocator_owner(int guest_allocator_active,
                                              int pointer_in_guest_heap)
{
    if (guest_allocator_active && pointer_in_guest_heap)
        return WEFT_MEM_OWNER_GUEST;
    return WEFT_MEM_OWNER_HOST;
}

const char *weft_memory_span_name(weft_memory_span_kind kind)
{
    switch (kind) {
    case WEFT_MEM_SPAN_UNMAPPED:
        return "unmapped";
    case WEFT_MEM_SPAN_GUEST:
        return "guest";
    case WEFT_MEM_SPAN_HOST:
        return "host";
    case WEFT_MEM_SPAN_MIXED:
        return "mixed";
    default:
        return "unknown";
    }
}
