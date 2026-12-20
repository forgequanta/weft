/* Place the 8-byte relocation slot at vaddr 0x7ffc: it crosses both the
 * 4KiB and 16KiB page boundary at 0x8000. Pad the following host page (which
 * the constructor marks read-only) so writes touching it fault. Direct
 * RIP-relative access avoids any GOT alias for the slot itself. */
    .section .weft_cross, "aw", @progbits
    .p2align 14
    .space 0x3ffc
    .globl weft_cross_slot
    .type weft_cross_slot, @object
    .size weft_cross_slot, 8
    .protected weft_cross_slot
weft_cross_slot:
    .quad cross_ifunc
    .space 0x4000

    .text
    .globl cross_slot_addr
    .type cross_slot_addr, @function
cross_slot_addr:
    lea weft_cross_slot(%rip), %rax
    ret
    .size cross_slot_addr, .-cross_slot_addr

    .globl cross_call
    .type cross_call, @function
cross_call:
    lea weft_cross_slot(%rip), %rax
    mov (%rax), %rax
    jmp *%rax
    .size cross_call, .-cross_call
