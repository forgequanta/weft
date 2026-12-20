/*
 * Task 4.5 red fixtures: large stack arguments and large guest stack frames.
 *
 * NBL layouts used by abi_runner.c:
 *   struct Big9K  <=> H{H{L128}H{L128}H{L128}H{L128}H{L128}H{L128}H{L128}H{L128}H{L128}}
 *                     (9 * 128 * 8 = 9216 bytes, passed by value on stack)
 *   struct Big8K  <=> H{H{L256}H{L256}H{L256}H{L256}}
 *                     (4 * 256 * 8 = 8192 bytes; two args = 16384 bytes)
 */
#include <stddef.h>
#include <stdint.h>

#define WEFT_EXPORT __attribute__((visibility("default")))

struct Big9K {
    int64_t v[9][128];
};

struct Big8K {
    int64_t v[4][256];
};

WEFT_EXPORT int64_t abi_big_stack_9k(struct Big9K s)
{
    int64_t sum = 0;
    size_t i, j;
    for (i = 0; i < 9; i++)
        for (j = 0; j < 128; j++)
            sum += s.v[i][j];
    return sum;
}

WEFT_EXPORT int64_t abi_big_stack_16k(struct Big8K a, struct Big8K b)
{
    int64_t sum = 0;
    size_t i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 256; j++)
            sum += a.v[i][j] + b.v[i][j];
    return sum;
}

WEFT_EXPORT int abi_large_frame_160k(int seed)
{
    volatile unsigned char buf[160u * 1024u];
    unsigned sum = 0;
    size_t i;
    for (i = 0; i < sizeof(buf); i++) {
        unsigned char v = (unsigned char)((seed + (int)(i * 7u)) & 0xFF);
        buf[i] = v;
        sum += v;
    }
    return (int)(sum & 0x7FFFFFFFu);
}

WEFT_EXPORT int abi_large_frame_8m(int seed)
{
    volatile unsigned char buf[8u * 1024u * 1024u];
    unsigned sum = 0;
    size_t i;
    for (i = 0; i < sizeof(buf); i++) {
        unsigned char v = (unsigned char)((seed + (int)(i * 5u)) & 0xFF);
        buf[i] = v;
        sum += v;
    }
    return (int)(sum & 0x7FFFFFFFu);
}
