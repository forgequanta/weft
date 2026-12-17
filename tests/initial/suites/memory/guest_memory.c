/*
 * x86_64 guest fixture for the memory-boundary initial suite (task 6.4a).
 *
 * Exported functions are called from the host runner through
 * weft_dlsym_with_signature:
 *   mem_try_map_fixed       (iFLL)  MAP_FIXED over a host mapping
 *   mem_guest_alloc_stress  (iFiLL) malloc/calloc/realloc/mmap/munmap stress
 *   mem_stack_addr          (LFv)   address of a guest stack local
 *   mem_alloc_probe         (LFL)   guest malloc address
 *   mem_free_probe          (vFp)   guest free
 *   mem_access_illegal      (iFL)   dereference an unmapped address
 */
#define _GNU_SOURCE

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))

static int range_overlaps(uint64_t addr, uint64_t size,
                          uint64_t avoid_lo, uint64_t avoid_hi)
{
    uint64_t end;

    if (avoid_hi <= avoid_lo || size == 0)
        return 0;
    end = addr + size;
    if (end < addr)
        return 1;
    return addr < avoid_hi && end > avoid_lo;
}

EXPORT int mem_try_map_fixed(uintptr_t addr, size_t len)
{
    void *p;

    if (len == 0)
        return -EINVAL;

    p = mmap((void *)addr, len, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) {
        int err = errno;
        return err != 0 ? -err : -1;
    }

    /*
     * Reaching here means the engine allowed a MAP_FIXED over a host
     * mapping.  Clobber the first bytes so the host can detect corruption
     * even beyond the mapping replacement itself.
     */
    memset(p, 0x41, len < 64 ? len : 64);
    return 0;
}

EXPORT int mem_guest_alloc_stress(int iterations,
                                  uintptr_t avoid_lo, uintptr_t avoid_hi)
{
    int i;

    if (iterations <= 0)
        iterations = 1;

    for (i = 0; i < iterations; i++) {
        size_t sz = 1 + (size_t)((i * 37) % 2048);
        unsigned char *p;
        unsigned char *q;
        unsigned char *r;
        size_t j;
        size_t map_len = 64 * 1024;
        void *m;

        /* malloc / write / verify / free */
        p = (unsigned char *)malloc(sz);
        if (p == NULL)
            return -1;
        if (range_overlaps((uint64_t)(uintptr_t)p, (uint64_t)sz,
                           avoid_lo, avoid_hi)) {
            free(p);
            return -2;
        }
        for (j = 0; j < sz; j++)
            p[j] = (unsigned char)((i + j) & 0xff);
        for (j = 0; j < sz; j++) {
            if (p[j] != (unsigned char)((i + j) & 0xff)) {
                free(p);
                return -3;
            }
        }
        free(p);

        /* calloc must return zeroed memory */
        {
            size_t csz = 1 + (size_t)((i * 13) % 512);
            q = (unsigned char *)calloc(1, csz);
            if (q == NULL)
                return -4;
            if (range_overlaps((uint64_t)(uintptr_t)q, (uint64_t)csz,
                               avoid_lo, avoid_hi)) {
                free(q);
                return -2;
            }
            for (j = 0; j < csz; j++) {
                if (q[j] != 0) {
                    free(q);
                    return -5;
                }
            }
            q[0] = 0x7b;
            free(q);
        }

        /* realloc must preserve the existing prefix */
        {
            size_t rsz = 1 + (size_t)((i * 11) % 96);
            r = (unsigned char *)malloc(rsz);
            if (r == NULL)
                return -6;
            if (range_overlaps((uint64_t)(uintptr_t)r, (uint64_t)rsz,
                               avoid_lo, avoid_hi)) {
                free(r);
                return -2;
            }
            for (j = 0; j < rsz; j++)
                r[j] = (unsigned char)(0x5a ^ (unsigned char)j);
            r = (unsigned char *)realloc(r, 1024);
            if (r == NULL)
                return -7;
            if (range_overlaps((uint64_t)(uintptr_t)r, 1024,
                               avoid_lo, avoid_hi)) {
                free(r);
                return -2;
            }
            for (j = 0; j < rsz; j++) {
                if (r[j] != (unsigned char)(0x5a ^ (unsigned char)j)) {
                    free(r);
                    return -8;
                }
            }
            r[1023] = 0x33;
            free(r);
        }

        /* mmap / unmap a legal anonymous region */
        m = mmap(NULL, map_len, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED)
            return -9;
        if (range_overlaps((uint64_t)(uintptr_t)m, (uint64_t)map_len,
                           avoid_lo, avoid_hi)) {
            munmap(m, map_len);
            return -10;
        }
        for (j = 0; j < map_len; j += 4096)
            ((unsigned char *)m)[j] = (unsigned char)(i & 0xff);
        for (j = 0; j < map_len; j += 4096) {
            if (((unsigned char *)m)[j] != (unsigned char)(i & 0xff)) {
                munmap(m, map_len);
                return -11;
            }
        }
        if (munmap(m, map_len) != 0)
            return -12;
    }

    return 0;
}

EXPORT uint64_t mem_stack_addr(void)
{
    volatile unsigned char local_marker = 1;
    volatile uintptr_t addr = (uintptr_t)&local_marker;
    return (uint64_t)addr;
}

EXPORT uint64_t mem_alloc_probe(size_t size)
{
    unsigned char *p;

    if (size == 0)
        size = 64;
    p = (unsigned char *)malloc(size);
    if (p == NULL)
        return 0;
    memset(p, 0x5c, size);
    return (uint64_t)(uintptr_t)p;
}

EXPORT void mem_free_probe(void *ptr)
{
    free(ptr);
}

EXPORT int mem_access_illegal(uintptr_t addr)
{
    volatile unsigned char *p = (volatile unsigned char *)addr;
    *p = 0x5a;
    return (int)*p;
}
