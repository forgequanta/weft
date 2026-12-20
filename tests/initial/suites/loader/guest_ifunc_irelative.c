/* Local/hidden IFUNC fixture (task 5.5): linker emits R_X86_64_IRELATIVE
 * for the hidden resolver/function pair referenced by assembly slot. */
extern void *irel_slot;

static volatile int irelative_resolver_calls = 0;

static int irelative_impl(void)
{
    return 66;
}

static void *irelative_resolver(void)
{
    irelative_resolver_calls++;
    return (void *)irelative_impl;
}

__attribute__((visibility("hidden")))
int hidden_ifunc(void) __attribute__((ifunc("irelative_resolver")));

int irelative_call(void)
{
    int (*volatile fn)(void) = (int (*)(void))irel_slot;
    return fn();
}

int irelative_resolver_count(void)
{
    return irelative_resolver_calls;
}
