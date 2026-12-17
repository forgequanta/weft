/*
 * Good guest fixture: depends on libguest_dep_b.so via $ORIGIN RUNPATH and on
 * the wrapped system libc (strlen), with no unresolved symbols.
 */
#include <string.h>

extern int dep_b_value(void);

int guest_good_call(void)
{
    return dep_b_value() + 1;
}

int guest_good_len(const char *s)
{
    return (int)strlen(s);
}
