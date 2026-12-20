/* Undefined symbol used for RTLD_NOW failure and RTLD_LAZY late-binding. */
#include <dlfcn.h>
#include <stddef.h>

extern int weft_missing_symbol(int x);

int call_missing(int x)
{
    return weft_missing_symbol(x);
}

/* Recoverable guest libdl failure: dlsym returns NULL and leaves box64's dl
 * error pending, but guest execution continues and returns a normal value. */
int call_dlsym_missing_ignored(void)
{
    void *p = dlsym(RTLD_DEFAULT, "definitely_missing_symbol_xyz");
    return p == NULL ? 42 : 99;
}
