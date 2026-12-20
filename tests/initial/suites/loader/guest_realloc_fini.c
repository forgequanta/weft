/* Destructor re-enters the public loader through a host callback so a
 * capacity-triggered dllibs realloc happens while this library is unloading.
 * The strlen reference forces a NEEDED libc.so.6 dependency so unloading also
 * exercises wrapped libc/libdl teardown ordering. */
#include <string.h>
extern int weft_realloc_open_b(void);

int realloc_a_len(const char *s)
{
    return (int)strlen(s);
}

__attribute__((destructor)) static void realloc_fini(void)
{
    (void)weft_realloc_open_b();
}
