/*
 * x86_64 guest fixture for the Weft signals/diagnostics initial suite.
 *
 * Built by tests/initial/build_guest.sh (zig cc -target x86_64-linux-gnu).
 * All exported functions have simple signatures so the host runner can call
 * them through weft_dlsym_with_signature once the implementation exists.
 */
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>

static volatile sig_atomic_t guest_usr1_count;

static void guest_usr1_handler(int sig)
{
    (void)sig;
    guest_usr1_count++;
}

/*
 * Install a guest-side SIGUSR1 handler, raise SIGUSR1, and report how many
 * times the handler ran. Returns 1 on success, negative errno-ish on failure.
 */
__attribute__((noinline, visibility("default")))
int guest_sigusr1_self_test(void)
{
    struct sigaction sa;
    struct sigaction old;
    int rc;

    memset(&sa, 0, sizeof(sa));
    memset(&old, 0, sizeof(old));
    sa.sa_handler = guest_usr1_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGUSR1, &sa, &old) != 0)
        return -100 - errno;

    guest_usr1_count = 0;
    rc = raise(SIGUSR1);
    {
        int saved_errno = errno;
        sigaction(SIGUSR1, &old, NULL);
        errno = saved_errno;
    }

    if (rc != 0)
        return -200 - errno;
    return (int)guest_usr1_count;
}

/*
 * Raise SIGUSR1 without installing a guest handler. The host may have installed
 * a handler before weft_load; Weft must not swallow the signal.
 * Returns 0 on raise success, negative on failure.
 */
__attribute__((noinline, visibility("default")))
int guest_raise_sigusr1(void)
{
    int rc = raise(SIGUSR1);
    if (rc != 0)
        return -errno;
    return 0;
}

/*
 * Deliberately dereference an unmapped low address. Kept in its own noinline
 * exported symbol so diagnostics can resolve symbol/offset and the host test
 * can compare the logged guest PC against this function's runtime address.
 */
volatile uintptr_t guest_crash_target = (uintptr_t)0x1000;

__attribute__((noinline, visibility("default")))
void guest_crash_invalid_access(void)
{
    volatile int *p = (volatile int *)guest_crash_target;
    *p = 0x41424344;
}
