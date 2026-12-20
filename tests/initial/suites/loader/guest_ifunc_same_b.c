/* Same-name IFUNC library B (task 5.4): resolver returns 22 and its wrapper
 * calls through a dynamic relocation slot bound to this library's symbol. */
extern void *shared_slot_b;

static int shared_ifunc_impl(void)
{
    return 22;
}

static void *shared_ifunc_resolver(void)
{
    return (void *)shared_ifunc_impl;
}

int shared_ifunc(void) __attribute__((ifunc("shared_ifunc_resolver")));

int b_call_shared(void)
{
    int (*volatile fn)(void) = (int (*)(void))shared_slot_b;
    return fn();
}
