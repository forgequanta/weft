#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char** environ;

static void on_atexit(void)
{
    printf("ATEXIT\n");
    fflush(stdout);
}

int main(int argc, char** argv)
{
    atexit(on_atexit);
    for (int i = 0; i < argc; ++i) {
        if (i == 0)
            printf("argv0=%s\n", argv[i]);
        else
            printf("arg%d=%s\n", i, argv[i]);
    }
    for (int i = 0; environ && environ[i]; ++i)
        printf("env=%s\n", environ[i]);
    int fds_open = 0, fds_closed = 0;
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "fd=", 3) == 0) {
            int fd = atoi(argv[i] + 3);
            if (fcntl(fd, F_GETFD) >= 0)
                ++fds_open;
            else
                ++fds_closed;
        }
    }
    if (fds_open || fds_closed)
        printf("FDCHECK open=%d closed=%d\n", fds_open, fds_closed);
    fflush(stdout);
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "uexit") == 0) {
            fflush(stdout);
            _exit(43);
        }
    }
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "exit=", 5) == 0)
            return atoi(argv[i] + 5);
    }
    return 0;
}
