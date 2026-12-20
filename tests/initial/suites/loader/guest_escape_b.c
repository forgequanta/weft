extern int weft_escape_fixup(void);

static int escape_impl(void)
{
    return 5;
}

static void *escape_resolver(void)
{
    (void)weft_escape_fixup();
    return (void *)escape_impl;
}

int escape_ifunc(void) __attribute__((ifunc("escape_resolver")));

int escape_call(void)
{
    int (*volatile fn)(void) = escape_ifunc;
    return fn ? fn() : -1;
}
