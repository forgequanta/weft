/*
 * x86_64 guest fixture for the Weft signals/diagnostics initial suite.
 *
 * Built by tests/initial/build_guest.sh (zig cc -target x86_64-linux-gnu).
 * All exported functions have simple signatures so the host runner can call
 * them through weft_dlsym_with_signature once the implementation exists.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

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

/* Task 6.1: install a guest SIGUSR1 handler and leave it installed (do not
 * restore the previous disposition).  Host must restore its original handler
 * when the engine is unloaded. */
static void guest_usr1_leave_handler(int sig)
{
    (void)sig;
    guest_usr1_count++;
}

__attribute__((noinline, visibility("default")))
int guest_install_usr1_leave_handler(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = guest_usr1_leave_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa, NULL) != 0)
        return -errno;
    return 0;
}

/* Task 6.1: execute UD2 so box64 reaches EmitSignal(X64_SIGILL).  With no
 * guest handler, the host SA_SIGINFO handler must be chained with a valid
 * siginfo_t/ucontext_t (and must not be bypassed in host_dispatch mode).
 * Record the guest stack pointer and pin RAX so the host handler can verify
 * the ucontext carries guest register state, not Weft-internal addresses. */
volatile unsigned long guest_ud2_rsp;

__attribute__((noinline, visibility("default")))
void guest_exec_ud2(void)
{
    unsigned long sp;
    __asm__ __volatile__("mov %%rsp, %0" : "=r"(sp));
    guest_ud2_rsp = sp;
    __asm__ __volatile__("movabs $0x1122334455667788, %%rax\n\tud2"
                         ::: "rax", "memory");
}

/* Task 6.1 follow-up: guest writes an SA_SIGINFO disposition with a NULL
 * handler (Linux distinguishes this from plain SIG_DFL via the SA_SIGINFO
 * flag).  Unload must still restore the host's original handler. */
__attribute__((noinline, visibility("default")))
int guest_set_usr1_siginfo_null(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = NULL;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0)
        return -errno;
    return 0;
}

static void guest_trap_dummy(int sig)
{
    (void)sig;
}

/* Task 6.1 follow-up: first let Weft save the host SIGTRAP disposition via a
 * guest modification, then restore guest SIGTRAP to SIG_DFL.  Used to check
 * host_dispatch chain fallback reads the host's live handler afterwards. */
__attribute__((noinline, visibility("default")))
int guest_prepare_sigtrap_default(void)
{
    struct sigaction sa;
    struct sigaction def;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = guest_trap_dummy;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTRAP, &sa, NULL) != 0)
        return -errno;
    memset(&def, 0, sizeof(def));
    def.sa_handler = SIG_DFL;
    sigemptyset(&def.sa_mask);
    if (sigaction(SIGTRAP, &def, NULL) != 0)
        return -errno;
    return 0;
}

__attribute__((noinline, visibility("default")))
void guest_exec_trap(void)
{
    __asm__ __volatile__("int $3");
}

/* Guest-side SA_SIGINFO handler/ucontext contract: the guest handler must
 * receive the x86_64 ucontext Weft builds with the guest fault PC/SP.  It
 * exits directly with a distinguishing status (77 valid, 78 null args/bad
 * fields, 79 wrong PC/SP) so the host can assert guest register provenance. */
static void guest_siginfo_ill_handler(int sig, siginfo_t *info, void *uctx)
{
    ucontext_t *uc;
    unsigned long pc;
    unsigned long sp;
    unsigned long lo;

    if (sig != SIGILL || info == NULL || uctx == NULL)
        _exit(78);
    uc = (ucontext_t *)uctx;
#if defined(__x86_64__)
    pc = (unsigned long)uc->uc_mcontext.gregs[REG_RIP];
    sp = (unsigned long)uc->uc_mcontext.gregs[REG_RSP];
#else
    pc = 0;
    sp = 0;
#endif
    lo = (unsigned long)(uintptr_t)&guest_exec_ud2;
    if (pc >= lo && pc < lo + 64 && sp != 0 &&
        sp == (unsigned long)guest_ud2_rsp)
        _exit(77);
    _exit(79);
}

__attribute__((noinline, visibility("default")))
int guest_ud2_with_siginfo_handler(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = guest_siginfo_ill_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGILL, &sa, NULL) != 0)
        return -errno;
    guest_exec_ud2();
    return 0;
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
