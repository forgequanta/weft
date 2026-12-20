/*
 * Task 7.2 stress fixture: large stack argument and by-value aggregate unpack
 * under the sanitized Weft ABI/frame implementation.
 *
 * 1. A 256-integer signature (the parser maximum) places 250 stack slots at
 *    the very end of a writable page followed by a PROT_NONE guard page;
 *    every register/stack argument is unpacked and verified.
 * 2. Two 8 KiB by-value structs (16 KiB total stack arguments) are unpacked
 *    through weft_bridge_unpack_args and compared byte-for-byte.
 * Multiple host threads repeat parse/unpack/free concurrently to stress the
 * sanitized allocator/frame paths for ASan+UBSan and TSan.
 */
#define _GNU_SOURCE 1
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bridge/weft_bridge.h"
#include "sig/weft_sig.h"

#define ARG_COUNT 256
#define THREADS 4

static atomic_int g_failures;

static int run_one_worker(long worker_id, long iterations)
{
    long page = sysconf(_SC_PAGESIZE);
    unsigned char *map;
    unsigned char *end;
    char *sig256;
    weft_sig_parsed *parsed256 = NULL;
    weft_sig_parsed *parsed_big = NULL;
    static const char *const big_sig =
        "lFH{H{L256}H{L256}H{L256}H{L256}}"
        "H{H{L256}H{L256}H{L256}H{L256}}";
    char err[256];
    int failed = 0;

    if (page <= 0)
        page = 4096;
    map = mmap(NULL, (size_t)page * 2u, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (map == MAP_FAILED)
        return -1;
    if (mprotect(map + page, (size_t)page, PROT_NONE) != 0) {
        munmap(map, (size_t)page * 2u);
        return -1;
    }
    end = map + page;
    sig256 = (char *)malloc(4u + ARG_COUNT);
    if (sig256 == NULL) {
        munmap(map, (size_t)page * 2u);
        return -1;
    }
    sig256[0] = 'v';
    sig256[1] = 'F';
    for (int i = 0; i < ARG_COUNT; i++)
        sig256[2 + i] = 'i';
    sig256[2 + ARG_COUNT] = '\0';
    err[0] = '\0';
    if (weft_sig_parse(sig256, &parsed256, err, sizeof(err)) != WEFT_OK ||
        weft_sig_parse(big_sig, &parsed_big, err, sizeof(err)) != WEFT_OK) {
        fprintf(stderr,
                "stress.large_stack_args: parse failed worker=%ld err=%s\n",
                worker_id, err);
        free(sig256);
        munmap(map, (size_t)page * 2u);
        return -1;
    }

    for (long it = 0; it < iterations && !failed; it++) {
        /* 256 ints: 6 in registers, 250 stack slots (2000 bytes). */
        weft_guest_regs regs;
        weft_bridge_frame frame;
        weft_abi_value *args = NULL;
        size_t count = 0;
        uint64_t sret = 0;
        size_t stack_bytes = (ARG_COUNT - 6u) * 8u;
        uint64_t start = (uint64_t)(uintptr_t)(end - stack_bytes);

        memset(&frame, 0, sizeof(frame));
        memset(&regs, 0, sizeof(regs));
        memset(end - stack_bytes, 0xAA, stack_bytes);
        for (int i = 0; i < ARG_COUNT; i++) {
            int32_t value = (int32_t)(worker_id * 100000 + it * 37 + i);
            uint64_t v = (uint64_t)(int64_t)value;
            switch (i) {
            case 0: regs.rdi = v; break;
            case 1: regs.rsi = v; break;
            case 2: regs.rdx = v; break;
            case 3: regs.rcx = v; break;
            case 4: regs.r8 = v; break;
            case 5: regs.r9 = v; break;
            default:
                memcpy(end - stack_bytes + (size_t)(i - 6) * 8u, &value,
                       sizeof(value));
                break;
            }
        }
        frame.regs = regs;
        frame.regs.rsp = start - 8u;
        frame.stack_lo = (uint64_t)(uintptr_t)map;
        frame.stack_hi = (uint64_t)(uintptr_t)end;
        err[0] = '\0';
        if (weft_bridge_unpack_args(parsed256, &frame, &args, &count, &sret,
                                    err, sizeof(err)) != WEFT_OK ||
            count != ARG_COUNT) {
            fprintf(stderr,
                    "stress.large_stack_args: unpack256 failed worker=%ld "
                    "count=%zu err=%s\n",
                    worker_id, count, err);
            failed = 1;
            break;
        }
        for (int i = 0; i < ARG_COUNT; i++) {
            int32_t expected =
                (int32_t)(worker_id * 100000 + it * 37 + i);
            if (args[i].kind != WEFT_ABI_VALUE_INT ||
                (int32_t)args[i].u64 != expected) {
                fprintf(stderr,
                        "stress.large_stack_args: arg[%d] mismatch worker=%ld "
                        "got=%d expected=%d\n",
                        i, worker_id, (int)args[i].u64, expected);
                failed = 1;
                break;
            }
        }
        weft_bridge_values_free(args, count);
        if (failed)
            break;

        /* Two 8 KiB by-value aggregates in the stack argument area. */
        {
            const size_t struct_bytes = 8192;
            const size_t total = struct_bytes * 2u;
            unsigned char *src0 = end - total;
            unsigned char *src1 = end - struct_bytes;
            weft_bridge_frame bframe;
            weft_abi_value *bargs = NULL;
            size_t bcount = 0;
            uint64_t bsret = 0;

            for (size_t i = 0; i < struct_bytes; i++) {
                src0[i] = (unsigned char)((i + (size_t)it + worker_id) & 0xFF);
                src1[i] =
                    (unsigned char)((i * 3u + (size_t)it + worker_id) & 0xFF);
            }
            memset(&bframe, 0, sizeof(bframe));
            bframe.regs.rsp = (uint64_t)(uintptr_t)(src0 - 8u);
            bframe.stack_lo = (uint64_t)(uintptr_t)map;
            bframe.stack_hi = (uint64_t)(uintptr_t)end;
            err[0] = '\0';
            if (weft_bridge_unpack_args(parsed_big, &bframe, &bargs, &bcount,
                                        &bsret, err, sizeof(err)) != WEFT_OK ||
                bcount != 2 || bargs == NULL) {
                fprintf(stderr,
                        "stress.large_stack_args: unpack big failed worker=%ld "
                        "count=%zu err=%s\n",
                        worker_id, bcount, err);
                failed = 1;
                break;
            }
            if (bargs[0].kind != WEFT_ABI_VALUE_MEMORY ||
                bargs[0].size != struct_bytes || bargs[0].ptr == NULL ||
                memcmp(bargs[0].ptr, src0, struct_bytes) != 0 ||
                bargs[1].kind != WEFT_ABI_VALUE_MEMORY ||
                bargs[1].size != struct_bytes || bargs[1].ptr == NULL ||
                memcmp(bargs[1].ptr, src1, struct_bytes) != 0) {
                fprintf(stderr,
                        "stress.large_stack_args: big struct mismatch "
                        "worker=%ld it=%ld\n",
                        worker_id, it);
                failed = 1;
            }
            weft_bridge_values_free(bargs, bcount);
        }
    }
    weft_sig_free(parsed256);
    weft_sig_free(parsed_big);
    free(sig256);
    munmap(map, (size_t)page * 2u);
    return failed ? 1 : 0;
}

struct worker_arg {
    long id;
    long iterations;
};

static void *worker_thread(void *opaque)
{
    struct worker_arg *a = (struct worker_arg *)opaque;
    int rc = run_one_worker(a->id, a->iterations);
    if (rc != 0)
        atomic_fetch_add_explicit(&g_failures, 1, memory_order_relaxed);
    return NULL;
}

int main(void)
{
    const char *env = getenv("WEFT_STRESS_ITERS");
    long iterations = 30;
    pthread_t tids[THREADS];
    struct worker_arg args[THREADS];

    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long v = strtol(env, &end, 10);
        if (end != NULL && *end == '\0' && v > 0)
            iterations = v;
    }
    alarm(60);
    atomic_init(&g_failures, 0);
    for (int i = 0; i < THREADS; i++) {
        args[i].id = i;
        args[i].iterations = iterations;
        if (pthread_create(&tids[i], NULL, worker_thread, &args[i]) != 0) {
            fprintf(stderr, "stress.large_stack_args: pthread_create %d\n", i);
            return 1;
        }
    }
    for (int i = 0; i < THREADS; i++)
        pthread_join(tids[i], NULL);
    if (atomic_load(&g_failures) != 0)
        return 1;
    printf("[PASS] stress.abi.large_stack_args: %ld iterations x %d threads "
           "(256 args / 16KiB by-value)\n",
           iterations, THREADS);
    fflush(stdout);
    return 0;
}
