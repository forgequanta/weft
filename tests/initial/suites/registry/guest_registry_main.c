/* x86_64 guest fixture for task 4.6 symbol resolution hook.
 *
 * References undefined host symbols `test_host_i` (function, PLT) and
 * `test_host_data` (data, GOT) plus a normal wrapped libc symbol `strlen`.
 */
#include <stddef.h>

extern int test_host_i(int x);
extern int test_host_data;
extern size_t strlen(const char *s);

int call_test_host_i(int x)
{
    return test_host_i(x);
}

int read_test_host_data(void)
{
    return test_host_data;
}

void write_test_host_data(int value)
{
    test_host_data = value;
}

int call_guest_strlen(const char *s)
{
    return (int)strlen(s);
}
