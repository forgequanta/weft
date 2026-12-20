/* Stable guest library that triggers a guest fork (box64 x64emu_fork path)
 * even after other guest libraries have been unloaded. */
#include <sys/wait.h>
#include <unistd.h>

int driver_fork(void)
{
    pid_t p = fork();
    int status = 0;
    if (p < 0)
        return -1;
    if (p == 0)
        _exit(0);
    while (waitpid(p, &status, 0) < 0)
        ;
    return WIFEXITED(status) ? 1 : 2;
}
