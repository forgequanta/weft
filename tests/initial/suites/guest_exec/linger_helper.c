#include <signal.h>
#include <string.h>
#include <unistd.h>

/* Long-running helper used to validate generic helper parent-death cleanup.
 * The "ignore-term" mode deliberately ignores SIGTERM so the watchdog must
 * escalate to SIGKILL if the embedded host process disappears. */
int main(int argc, char** argv)
{
    if (argc > 1 && strcmp(argv[1], "ignore-term") == 0)
        (void)signal(SIGTERM, SIG_IGN);
    for (;;)
        pause();
    return 0;
}
