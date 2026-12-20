/* Cross-page GOT/relocation slot fixture (task 5.4). guest_ifunc_cross_slot.S
 * places an 8-byte relocation slot at page offset 0xffc so the slot spans two
 * host pages. The constructor asks the host test via a registered hostfunc to
 * mark the second page read-only before weft_dlopen returns and IFUNC fixup
 * runs. */
#include <stdint.h>

extern uint64_t weft_cross_slot;
extern uintptr_t cross_slot_addr(void);
extern int weft_cross_protect(void *slot);

static int cross_ifunc_impl(void)
{
    return 55;
}

static void *cross_ifunc_resolver(void)
{
    return (void *)cross_ifunc_impl;
}

int cross_ifunc(void) __attribute__((ifunc("cross_ifunc_resolver")));

__attribute__((constructor)) static void cross_ctor(void)
{
    (void)weft_cross_protect((void *)cross_slot_addr());
}
