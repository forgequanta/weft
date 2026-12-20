/* Per-library private dynamic relocation slot against shared_ifunc. The
 * caller passes a unique WEFT_SLOT_SYM name so the slot variable itself is
 * never interposed, and .protected shared_ifunc keeps the relocation bound to
 * this library's own resolver/base. */
#ifndef WEFT_SLOT_SYM
#define WEFT_SLOT_SYM shared_slot_ptr
#endif
    .section .data.rel.ro, "aw", @progbits
    .globl WEFT_SLOT_SYM
    .type WEFT_SLOT_SYM, @object
    .size WEFT_SLOT_SYM, 8
    .protected WEFT_SLOT_SYM
WEFT_SLOT_SYM:
    .quad shared_ifunc
    .section .note.GNU-stack,"",@progbits
