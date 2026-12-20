/* Minimal guest ELF that depends on wrapped libc, used to check that repeated
 * final close/reopen does not leak wrapped bridge/host resources. */
#include <string.h>

int wrapped_libc_len(const char *s)
{
    return (int)strlen(s);
}
