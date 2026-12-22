#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

extern int host_fail_errno(int value);
extern int host_nested_bridge(int value);
extern int host_nested_preserve(int value);

int guest_fail_and_return_errno(void)
{
    errno = 0;
    int fd = open("/nonexistent/weft-errno-probe", O_RDONLY);
    int e = errno;
    if (fd >= 0)
        close(fd);
    return e;
}

int guest_call_host_and_check(int sentinel)
{
    errno = sentinel;
    int r = host_fail_errno(sentinel + 1);
    return (r == 1 && errno == sentinel) ? 1 : 0;
}

int guest_set_and_read(int value)
{
    errno = value;
    return errno;
}

int guest_inner_nested(int value)
{
    errno = value;
    int r = host_fail_errno(value + 10);
    return (r == 1 && errno == value) ? value : -1;
}

int guest_outer_nested(int outer, int inner)
{
    errno = outer;
    int r = host_nested_bridge(inner);
    int after = errno;
    return (r == 1 && after == outer) ? 1 : 0;
}

int guest_read_errno(void)
{
    return errno;
}

int guest_outer_preserve(int outer)
{
    errno = outer;
    int r = host_nested_preserve(outer);
    int after = errno;
    return (r == 1 && after == outer) ? 1 : 0;
}
