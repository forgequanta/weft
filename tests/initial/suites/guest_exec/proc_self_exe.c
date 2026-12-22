#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern char** environ;

int main(int argc, char** argv)
{
    if (argc > 1 && strcmp(argv[1], "reexec") == 0) {
        printf("PROC_SELF_OK\n");
        fflush(stdout);
        return 0;
    }
    char* args[] = {"again", "reexec", NULL};
    execve("/proc/self/exe", args, environ);
    perror("execve /proc/self/exe");
    return 3;
}
