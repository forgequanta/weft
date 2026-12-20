/*
 * Task 4.7 fixture: x87 control-word precision (PC) semantics and raw x87
 * result capture through the guest ABI. The host runner supplies raw 10-byte
 * x87 operands and compares the raw 10-byte result.
 */
#include <stdint.h>

#define WEFT_EXPORT __attribute__((visibility("default")))

/* Perform a single x87 fadd with the precision-control bits from pc_bits
 * (bits 8..9 of the x87 control word: 0=24-bit, 2=53-bit, 3=64-bit). */
WEFT_EXPORT void x87_precision_add(uint32_t pc_bits,
                                   const unsigned char *a10,
                                   const unsigned char *b10,
                                   unsigned char *out10)
{
    uint16_t oldcw = 0;
    uint16_t newcw = 0;

    __asm__ __volatile__("fnstcw %0" : "=m"(oldcw));
    newcw = (uint16_t)((oldcw & (uint16_t)~0x0300u) |
                       (uint16_t)(pc_bits & 0x0300u));
    __asm__ __volatile__("fldcw %0" : : "m"(newcw) : "memory");
    __asm__ __volatile__(
        "fldt (%[a])\n\t"
        "fldt (%[b])\n\t"
        "faddp %%st, %%st(1)\n\t"
        "fstpt (%[out])\n\t"
        :
        : [a] "r"(a10), [b] "r"(b10), [out] "r"(out10)
        : "memory");
    __asm__ __volatile__("fldcw %0" : : "m"(oldcw) : "memory");
}
