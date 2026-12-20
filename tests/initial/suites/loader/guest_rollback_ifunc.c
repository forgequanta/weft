/* IFUNC fixture whose resolver returns NULL after calling a host probe. The
 * probe resolves a symbol from the shared dependency into a global stub; the
 * eager IFUNC fixup then fails and must roll back the whole load while
 * invalidating that global stub. */
extern int weft_rollback_probe(void);

static void *rollback_resolver(void)
{
    (void)weft_rollback_probe();
    return (void *)0;
}

int rollback_ifunc(void) __attribute__((ifunc("rollback_resolver")));

int rollback_call(void)
{
    int (*volatile fn)(void) = rollback_ifunc;
    return fn();
}
