/* Dynamic data slot against a hidden IFUNC: emits R_X86_64_IRELATIVE whose
 * addend is the resolver offset (task 5.5). */
    .section .data.rel.ro, "aw", @progbits
    .globl irel_slot
    .type irel_slot, @object
    .size irel_slot, 8
    .protected irel_slot
irel_slot:
    .quad hidden_ifunc
    .section .note.GNU-stack,"",@progbits
