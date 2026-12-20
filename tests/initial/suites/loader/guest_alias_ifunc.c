/* IFUNC fixture used by loader.path_alias_close_busy: the resolver calls a
 * host callback so a second alias open of the same handle can be held while
 * the main thread attempts to close it. */
extern int weft_alias_block(int);

static int alias_impl(void)
{
    return 321;
}

static void *alias_resolver(void)
{
    (void)weft_alias_block(33);
    return (void *)alias_impl;
}

int alias_ifunc(void) __attribute__((ifunc("alias_resolver")));

int alias_call(void)
{
    int (*volatile fn)(void) = alias_ifunc;
    return fn();
}
