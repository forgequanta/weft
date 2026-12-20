/* Default-search IFUNC dependency fixture (task 5.4). Same IFUNC contract
 * as guest_ifunc_dep.c, built under a distinct soname for default-path tests. */
static int dep2_ifunc_impl(void)
{
    return 78;
}

static void *dep2_ifunc_resolver(void)
{
    return (void *)dep2_ifunc_impl;
}

int dep2_ifunc(void) __attribute__((ifunc("dep2_ifunc_resolver")));
