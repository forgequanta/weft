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
 *   mem_madvise             (iFLLi) guest madvise() with errno result
 *   mem_posix_madvise       (iFLLi) guest posix_madvise() return value
 *   mem_guest_madvise_check (iFv)   legal guest mmap + MADV_DONTNEED check
 *   mem_brk_current         (LFv)   guest current brk address
 *   mem_brk_probe           (iFiLL) read/write at current brk + offset
 *   mem_brk_grow_probe      (iFl)   legal guest sbrk growth/shrink probe
 *   mem_brk_grow_shrink_access (iFliL) access old brk after shrink
 *
 * The brk probes take a shared `marker` address and set it immediately before
 * the out-of-bounds access so the parent can distinguish a real target fault
 * from a setup-stage crash.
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

EXPORT int mem_madvise(uintptr_t addr, size_t len, int advice)
{
    errno = 0;
    if (madvise((void *)addr, len, advice) != 0)
        return errno != 0 ? errno : 1;
    return 0;
}

EXPORT int mem_posix_madvise(uintptr_t addr, size_t len, int advice)
{
    return posix_madvise((void *)addr, len, advice);
}

EXPORT int mem_guest_madvise_check(void)
{
    const size_t len = 64 * 1024;
    unsigned char *p = (unsigned char *)mmap(NULL, len,
                                             PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS,
                                             -1, 0);
    size_t i;

    if (p == MAP_FAILED)
        return -(errno != 0 ? errno : 1);
    for (i = 0; i < len; i++)
        p[i] = (unsigned char)(0x31u + (unsigned char)i);
    if (madvise(p, len, MADV_DONTNEED) != 0) {
        int err = errno != 0 ? errno : 1;
        munmap(p, len);
        return -err;
    }
    /* A legal guest anonymous mapping may be discarded and must read zero. */
    for (i = 0; i < len; i++) {
        if (p[i] != 0) {
            munmap(p, len);
            return -2;
        }
    }
    if (posix_madvise(p, len, POSIX_MADV_DONTNEED) != 0) {
        munmap(p, len);
        return -3;
    }
    munmap(p, len);
    return 0;
}

EXPORT int mem_brk_fixed_remap_shrink(int64_t grow, uintptr_t out_old)
{
    void *old;
    void *grown;
    void *q;
    uintptr_t target;
    size_t i;

    if (grow <= 0 || out_old == 0)
        return -1;
    old = sbrk(0);
    if (old == (void *)-1)
        return -2;
    grown = sbrk((intptr_t)grow);
    if (grown == (void *)-1)
        return -3;
    target = (uintptr_t)old + 0x4000u;
    q = mmap((void *)target, 0x4000u, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (q == MAP_FAILED) {
        int err = errno;
        (void)sbrk(-(intptr_t)grow);
        return -(10 + err);
    }
    if (q != (void *)target) {
        (void)sbrk(-(intptr_t)grow);
        return -4;
    }
    for (i = 0; i < 0x4000u; i++)
        ((unsigned char *)q)[i] = (unsigned char)(0x70u + i * 13u);
    if (mprotect(q, 0x4000u, PROT_READ) != 0) {
        int err = errno;
        (void)sbrk(-(intptr_t)grow);
        return -(60 + err);
    }
    if (sbrk(-(intptr_t)grow) == (void *)-1)
        return -5;
    *(uint64_t *)out_old = (uint64_t)(uintptr_t)old;
    return 0;
}

EXPORT int mem_madvise_advice_edge(void)
{
    const size_t len = 64 * 1024;
    unsigned char *p = (unsigned char *)mmap(NULL, len,
                                             PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS,
                                             -1, 0);
    if (p == MAP_FAILED)
        return -1;
    errno = 0;
    if (madvise(p, 0, 0x7fffffff) == 0 || errno != EINVAL) {
        munmap(p, len);
        return -2;
    }
    errno = 0;
    if (madvise(p, 0, MADV_DONTNEED) != 0) {
        munmap(p, len);
        return -3;
    }
#ifdef MADV_DONTNEED_LOCKED
    errno = 0;
    if (madvise(p, 0, MADV_DONTNEED_LOCKED) != 0) {
        munmap(p, len);
        return -4;
    }
#endif
    munmap(p, len);
    return 0;
}

EXPORT int mem_madvise_dontneed_locked_partial(void)
{
#ifdef MADV_DONTNEED_LOCKED
    const size_t len = 64 * 1024;
    unsigned char *p = (unsigned char *)mmap(NULL, len,
                                             PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS,
                                             -1, 0);
    size_t i;
    if (p == MAP_FAILED)
        return -1;
    for (i = 0; i < len; i++)
        p[i] = (unsigned char)(0x5au ^ (unsigned char)(i * 7u));
    if (madvise(p + 4096, 4096, MADV_DONTNEED_LOCKED) != 0) {
        int err = errno;
        munmap(p, len);
        return -(100 + err);
    }
    for (i = 4096; i < 8192; i++) {
        if (p[i] != 0) {
            munmap(p, len);
            return -2;
        }
    }
    for (i = 0; i < len; i++) {
        if (i >= 4096 && i < 8192)
            continue;
        if (p[i] != (unsigned char)(0x5au ^ (unsigned char)(i * 7u))) {
            munmap(p, len);
            return -3;
        }
    }
    munmap(p, len);
#endif
    return 0;
}

EXPORT int mem_madvise_shared_dontneed(void)
{
    const size_t len = 64 * 1024;
    unsigned char *p = (unsigned char *)mmap(NULL, len,
                                             PROT_READ | PROT_WRITE,
                                             MAP_SHARED | MAP_ANONYMOUS,
                                             -1, 0);
    size_t i;
    if (p == MAP_FAILED)
        return -1;
    for (i = 0; i < len; i++)
        p[i] = (unsigned char)(0xa5u ^ (unsigned char)(i * 3u));
    if (madvise(p + 4096, 4096, MADV_DONTNEED) != 0) {
        int err = errno;
        munmap(p, len);
        return -(20 + err);
    }
    for (i = 0; i < len; i++) {
        if (p[i] != (unsigned char)(0xa5u ^ (unsigned char)(i * 3u))) {
            munmap(p, len);
            return -2;
        }
    }
    if (madvise(p, len, MADV_DONTNEED) != 0) {
        int err = errno;
        munmap(p, len);
        return -(30 + err);
    }
    for (i = 0; i < len; i++) {
        if (p[i] != (unsigned char)(0xa5u ^ (unsigned char)(i * 3u))) {
            munmap(p, len);
            return -3;
        }
    }
    munmap(p, len);
    return 0;
}

EXPORT int mem_madvise_mixed_file(int fd)
{
    const size_t len = 128 * 1024;
    unsigned char *p = (unsigned char *)mmap(NULL, len,
                                             PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS,
                                             -1, 0);
    void *q;
    size_t i;
    int err;
    if (p == MAP_FAILED)
        return -1;
    for (i = 0; i < len; i++)
        p[i] = 0x5a;
    q = mmap(p + 0x4000, 0x4000, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_FIXED, fd, 0);
    if (q == MAP_FAILED) {
        err = errno;
        munmap(p, len);
        return -(100 + err);
    }
    if (q != p + 0x4000) {
        munmap(p, len);
        return -5;
    }
    for (i = 0; i < 0x4000; i++)
        ((unsigned char *)q)[i] = 0xaa;
    errno = 0;
    if (madvise(p + 0x1000, 0x10000, MADV_DONTNEED) == 0) {
        munmap(p, len);
        return -6;
    }
    err = errno;
    if (err != EPERM) {
        munmap(p, len);
        return -7;
    }
    if (p[0x1000] != 0x5a) {
        munmap(p, len);
        return -8;
    }
    if (p[0x4000] != 0xaa || p[0x4fff] != 0xaa) {
        munmap(p, len);
        return -9;
    }
    munmap(p, len);
    return 0;
}

static int mem_elf_probe_target(void)
{
    return 0x1234;
}

EXPORT int mem_madvise_elf_reject(void)
{
    uintptr_t page = (uintptr_t)&mem_elf_probe_target &
                     ~(uintptr_t)(4096 - 1);
    errno = 0;
    if (madvise((void *)page, 4096, MADV_DONTNEED) == 0)
        return -1;
    if (errno != EPERM)
        return -2;
    if (mem_elf_probe_target() != 0x1234)
        return -3;
    return 0;
}

/* A single read-only guest 4 KiB subpage inside a larger mapping must reject
 * the whole MADV_DONTNEED range during the per-guest-page validation pass
 * before any writable page is cleared. */
EXPORT int mem_madvise_subpage_ro_reject(void)
{
    const size_t len = 64 * 1024;
    unsigned char *p = (unsigned char *)mmap(
        NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    size_t i;

    if (p == MAP_FAILED)
        return -1;
    for (i = 0; i < len; i++)
        p[i] = 0x5a;
    if (mprotect(p + 4096, 4096, PROT_READ) != 0) {
        int e = errno;
        munmap(p, len);
        return -(10 + e);
    }
    errno = 0;
    if (madvise(p, len, MADV_DONTNEED) == 0) {
        munmap(p, len);
        return -2;
    }
    if (errno != EPERM) {
        munmap(p, len);
        return -3;
    }
    for (i = 0; i < len; i++) {
        if (p[i] != 0x5a) {
            munmap(p, len);
            return -4;
        }
    }
    munmap(p, len);
    return 0;
}

/* Non-DONTNEED advice on a guest range not aligned to the 16 KiB host page
 * must fail closed without changing contents. */
EXPORT int mem_madvise_unaligned_nondontneed(int require_einval)
{
    const size_t len = 64 * 1024;
    unsigned char *p = (unsigned char *)mmap(
        NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const int advs[2] = { MADV_NORMAL, MADV_WILLNEED };
    int a;
    size_t i;

    if (p == MAP_FAILED)
        return -1;
    for (i = 0; i < len; i++)
        p[i] = 0x5a;
    if (require_einval) {
        for (a = 0; a < 2; a++) {
            errno = 0;
            if (madvise(p + 4096, 4096, advs[a]) == 0) {
                munmap(p, len);
                return -2;
            }
            if (errno != EINVAL) {
                munmap(p, len);
                return -3;
            }
            for (i = 0; i < len; i++) {
                if (p[i] != 0x5a) {
                    munmap(p, len);
                    return -4;
                }
            }
        }
    }
    munmap(p, len);
    return 0;
}

/* ELF mappings must reject non-DONTNEED advice via the unified phase-1
 * guest/file validation with EPERM. */
EXPORT int mem_madvise_elf_nondontneed_reject(void)
{
    uintptr_t page = (uintptr_t)&mem_elf_probe_target &
                     ~(uintptr_t)(4096 - 1);
    const int advs[2] = { MADV_NORMAL, MADV_WILLNEED };
    int a;

    for (a = 0; a < 2; a++) {
        errno = 0;
        if (madvise((void *)page, 4096, advs[a]) == 0)
            return -1;
        if (errno != EPERM)
            return -2;
        if (mem_elf_probe_target() != 0x1234)
            return -3;
    }
    return 0;
}

/* A read-only guest 4 KiB subpage rejects non-DONTNEED advice with EPERM. */
EXPORT int mem_madvise_ro_nondontneed_reject(void)
{
    const size_t len = 64 * 1024;
    unsigned char *p = (unsigned char *)mmap(
        NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const int advs[2] = { MADV_NORMAL, MADV_WILLNEED };
    int a;
    size_t i;

    if (p == MAP_FAILED)
        return -1;
    for (i = 0; i < len; i++)
        p[i] = 0x5a;
    if (mprotect(p, 4096, PROT_READ) != 0) {
        int e = errno;
        munmap(p, len);
        return -(10 + e);
    }
    for (a = 0; a < 2; a++) {
        errno = 0;
        if (madvise(p, len, advs[a]) == 0) {
            munmap(p, len);
            return -2;
        }
        if (errno != EPERM) {
            munmap(p, len);
            return -3;
        }
        for (i = 0; i < len; i++) {
            if (p[i] != 0x5a) {
                munmap(p, len);
                return -4;
            }
        }
    }
    munmap(p, len);
    return 0;
}

/* File-backed guest mapping rejects non-DONTNEED advice with EPERM. */
EXPORT int mem_madvise_file_nondontneed_reject(int fd)
{
    const size_t len = 128 * 1024;
    unsigned char *p = (unsigned char *)mmap(
        NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const int advs[2] = { MADV_NORMAL, MADV_WILLNEED };
    void *q;
    int a;

    if (p == MAP_FAILED)
        return -1;
    q = mmap(p + 0x4000, 0x4000, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_FIXED, fd, 0);
    if (q == MAP_FAILED) {
        int e = errno;
        munmap(p, len);
        return -(20 + e);
    }
    if (q != p + 0x4000) {
        munmap(p, len);
        return -5;
    }
    memset(q, 0xaa, 0x4000);
    for (a = 0; a < 2; a++) {
        errno = 0;
        if (madvise(p + 0x4000, 0x4000, advs[a]) == 0) {
            munmap(p, len);
            return -2;
        }
        if (errno != EPERM) {
            munmap(p, len);
            return -3;
        }
        if (p[0x4000] != 0xaa || p[0x7fff] != 0xaa) {
            munmap(p, len);
            return -4;
        }
    }
    munmap(p, len);
    return 0;
}

EXPORT uint64_t mem_brk_current(void)
{
    void *cur = sbrk(0);
    if (cur == (void *)-1)
        return 0;
    return (uint64_t)(uintptr_t)cur;
}

EXPORT int mem_brk_probe(int write_flag, uint64_t offset, uintptr_t marker)
{
    uintptr_t cur = (uintptr_t)sbrk(0);
    volatile unsigned char *p;

    if (cur == (uintptr_t)-1 || cur == 0)
        return -1;
    if (marker != 0)
        __atomic_store_n((unsigned char *)marker, 0xa5, __ATOMIC_RELEASE);
    p = (volatile unsigned char *)(cur + (uintptr_t)offset);
    if (write_flag) {
        *p = 0x5a;
        return *p == 0x5a ? 0 : -2;
    }
    (void)*p;
    return 0;
}

EXPORT int mem_brk_grow_probe(int64_t grow)
{
    void *old;
    void *grown;
    volatile unsigned char *p;
    uint64_t off;

    if (grow <= 0)
        return -1;
    old = sbrk(0);
    if (old == (void *)-1)
        return -2;
    grown = sbrk((intptr_t)grow);
    if (grown == (void *)-1)
        return -(errno != 0 ? errno : 3);
    /* Exercise every newly added page plus a non-page-aligned tail byte. */
    for (off = 0; off < (uint64_t)grow; off += 4096u) {
        p = (volatile unsigned char *)((uintptr_t)old + (uintptr_t)off);
        *p = (unsigned char)(0x40u + (off / 4096u));
        if (*p != (unsigned char)(0x40u + (off / 4096u)))
            return -4;
    }
    p = (volatile unsigned char *)((uintptr_t)old + (uintptr_t)grow - 1u);
    *p = 0x5a;
    if (*p != 0x5a)
        return -4;
    if (sbrk(-(intptr_t)grow) == (void *)-1)
        return -5;
    return 0;
}

EXPORT int mem_brk_grow_shrink_access(int64_t grow, int write_flag,
                                      uintptr_t marker)
{
    void *old;
    void *grown;
    volatile unsigned char *p;

    if (grow <= 0)
        return -1;
    old = sbrk(0);
    if (old == (void *)-1)
        return -2;
    grown = sbrk((intptr_t)grow);
    if (grown == (void *)-1)
        return -(errno != 0 ? errno : 3);
    p = (volatile unsigned char *)((uintptr_t)old + (uintptr_t)grow - 1u);
    *p = 0x5a;
    if (*p != 0x5a)
        return -4;
    if (sbrk(-(intptr_t)grow) == (void *)-1)
        return -5;
    if (marker != 0)
        __atomic_store_n((unsigned char *)marker, 0xa5, __ATOMIC_RELEASE);
    p = (volatile unsigned char *)old;
    if (write_flag) {
        *p = 0x6b;
        return *p == 0x6b ? 0 : -6;
    }
    (void)*p;
    return 0;
}
