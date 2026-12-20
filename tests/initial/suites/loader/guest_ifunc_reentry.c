/* Resolver re-enters Weft loader API through a registered host function. */
extern int weft_reentry_probe(void);

static int reentry_ifunc_impl(void)
{
    return 88;
}

static void *reentry_ifunc_resolver(void)
{
    if (weft_reentry_probe() != 1)
        return (void *)0;
    return (void *)reentry_ifunc_impl;
}

int reentry_ifunc(void) __attribute__((ifunc("reentry_ifunc_resolver")));

int reentry_call(void)
{
    int (*volatile fn)(void) = reentry_ifunc;
    return fn();
}
