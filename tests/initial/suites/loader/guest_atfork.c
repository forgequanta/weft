/* Guest library registering pthread_atfork callbacks (task 5.4). */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

static void atfork_event(char c)
{
    const char *path = getenv("WEFT_LOADER_EVENT_LOG");
    int fd;
    if (path == NULL || path[0] == '\0')
        return;
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0)
        return;
    (void)write(fd, &c, 1);
    (void)close(fd);
}

static void atfork_prepare(void)
{
    atfork_event('p');
}

static void atfork_parent(void)
{
    atfork_event('P');
}

static void atfork_child(void)
{
    atfork_event('C');
}

int atfork_register(void)
{
    return pthread_atfork(atfork_prepare, atfork_parent, atfork_child);
}

int atfork_ping(void)
{
    atfork_event('M');
    return 7;
}
