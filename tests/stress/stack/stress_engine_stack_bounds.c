/*
 * Task 4.4/4.5 stack boundary regression fixture.
 *
 * 4.4 replaced the fixed 4096-byte stack pre-read / copy with lazy guest-frame
 * reads through src/abi/frame.c.  This fixture maps two pages with the second
 * page PROT_NONE and places stack arguments at the very end of the first page:
 * legal register/stack reads must succeed, while a slot past stack_hi must
 * fail as WEFT_ERR_INVALID without touching the guard page or crashing.
 */
#define _GNU_SOURCE 1
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "abi/frame.h"
#include "bridge/weft_bridge.h"
#include "sig/weft_sig.h"

static int g_fail;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            g_fail++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,        \
                    #cond);                                                \
        }                                                                  \
    } while (0)

static int parse_ok(const char *sig, weft_sig_parsed **out)
{
    char err[256];
    int rc;
    err[0] = '\0';
    *out = NULL;
    rc = weft_sig_parse(sig, out, err, sizeof(err));
    if (rc != WEFT_OK) {
        g_fail++;
        fprintf(stderr, "FAIL parse \"%s\": %s\n", sig, err);
    }
    return rc;
}

int main(void)
{
    long page = sysconf(_SC_PAGESIZE);
    unsigned char *map;
    uint64_t base;
    unsigned char *end;
    char err[256];

    if (page <= 0)
        page = 4096;
    map = mmap(NULL, (size_t)page * 2u, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED) {
        fprintf(stderr, "FAIL stress.stack: mmap failed\n");
        return 1;
    }
    if (mprotect(map + page, (size_t)page, PROT_NONE) != 0) {
        fprintf(stderr, "FAIL stress.stack: mprotect failed\n");
        munmap(map, (size_t)page * 2u);
        return 1;
    }
    base = (uint64_t)(uintptr_t)map;
    end = map + page;
    memset(map, 0, (size_t)page);

    /* 1. Lazy direct frame read of one 8-byte stack slot at the page end. */
    {
        weft_sig_parsed *sig = NULL;
        weft_frame_view view;
        weft_abi_value out;
        uint64_t v = 0x11223344FFFFFFFFULL;
        memcpy(end - 8, &v, 8);
        memset(&view, 0, sizeof(view));
        view.stack_addr = (uint64_t)(uintptr_t)(end - 8);
        view.stack_lo = base;
        view.stack_hi = base + (uint64_t)page;
        view.int_used = 6; /* force the scalar integer spill to the stack */
        if (parse_ok("vFi", &sig) == WEFT_OK) {
            err[0] = '\0';
            CHECK(weft_frame_read_arg(&view, &sig->args[0], &out, 1, err,
                                      sizeof(err)) == WEFT_OK);
            CHECK(out.kind == WEFT_ABI_VALUE_INT);
            CHECK(out.u64 == 0xFFFFFFFFFFFFFFFFULL);
            weft_sig_free(sig);
        }
    }

    /* 2. Bridge unpack: 8 ints, last two stack slots occupy the final 16
     * bytes of the writable page. */
    {
        weft_sig_parsed *sig = NULL;
        weft_bridge_frame frame;
        weft_abi_value *args = NULL;
        size_t count = 0;
        uint64_t sret = 0;
        uint64_t s0 = 7, s1 = 8;
        memcpy(end - 16, &s0, 8);
        memcpy(end - 8, &s1, 8);
        memset(&frame, 0, sizeof(frame));
        frame.regs.rdi = 1;
        frame.regs.rsi = 2;
        frame.regs.rdx = 3;
        frame.regs.rcx = 4;
        frame.regs.r8 = 5;
        frame.regs.r9 = 6;
        frame.regs.rsp = (uint64_t)(uintptr_t)(end - 24);
        frame.stack_lo = base;
        frame.stack_hi = base + (uint64_t)page;
        if (parse_ok("vFiiiiiiii", &sig) == WEFT_OK) {
            err[0] = '\0';
            CHECK(weft_bridge_unpack_args(sig, &frame, &args, &count, &sret,
                                          err, sizeof(err)) == WEFT_OK);
            CHECK(count == 8);
            if (count == 8) {
                CHECK((int32_t)args[6].u64 == 7);
                CHECK((int32_t)args[7].u64 == 8);
            }
            weft_bridge_values_free(args, count);
            weft_sig_free(sig);
        }
    }

    /* 3. A stack slot crossing stack_hi must fail safely without reading the
     * PROT_NONE guard page. */
    {
        weft_sig_parsed *sig = NULL;
        weft_bridge_frame frame;
        weft_abi_value *args = NULL;
        size_t count = 0;
        uint64_t sret = 0;
        memset(&frame, 0, sizeof(frame));
        frame.regs.rdi = 1;
        frame.regs.rsi = 2;
        frame.regs.rdx = 3;
        frame.regs.rcx = 4;
        frame.regs.r8 = 5;
        frame.regs.r9 = 6;
        /* rsp+8 == guard page start */
        frame.regs.rsp = (uint64_t)(uintptr_t)(end - 8);
        frame.stack_lo = base;
        frame.stack_hi = base + (uint64_t)page;
        if (parse_ok("vFiiiiiii", &sig) == WEFT_OK) {
            err[0] = '\0';
            CHECK(weft_bridge_unpack_args(sig, &frame, &args, &count, &sret,
                                          err, sizeof(err)) == WEFT_ERR_INVALID);
            weft_sig_free(sig);
        }
    }

    munmap(map, (size_t)page * 2u);
    if (g_fail != 0) {
        fprintf(stderr, "stress.stack.stack_bounds: %d failed\n", g_fail);
        return 1;
    }
    printf("[PASS] stress.stack.stack_bounds: lazy page-boundary reads and "
           "bounds rejection\n");
    return 0;
}
