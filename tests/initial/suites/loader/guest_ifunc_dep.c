/* IFUNC dependency fixture (task 5.4): resolver returns implementation 77. */
static int dep_ifunc_impl(void)
{
    return 77;
}

static void *dep_ifunc_resolver(void)
{
    return (void *)dep_ifunc_impl;
}

int dep_ifunc(void) __attribute__((ifunc("dep_ifunc_resolver")));

int dep_call_ifunc(void)
{
    int (*volatile fn)(void) = dep_ifunc;
    return fn();
}
