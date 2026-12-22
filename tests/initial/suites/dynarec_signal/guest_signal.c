#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

static volatile sig_atomic_t g_count;
static volatile sig_atomic_t g_bad;
static volatile sig_atomic_t g_sig_seen;
static volatile sig_atomic_t g_check_sentinels;
static volatile uint64_t g_flags;
static volatile uint64_t g_saved_flags;
static volatile uint64_t g_saved_r10;
static volatile uint64_t g_saved_r12;
static volatile uint64_t g_saved_r13;
static volatile uint64_t g_saved_r14;
static volatile uint64_t g_saved_r15;
static uint64_t g_expect[4];
static sigjmp_buf g_jmp;

extern int host_signal_ready(void);
extern int host_signal_done(void);
__attribute__((used)) static int (*const g_host_signal_refs[])(void) = {
    host_signal_ready,
    host_signal_done,
};

int guest_getpid_call(void)
{
    return (int)getpid();
}

void guest_clear_sentinel_check(void)
{
    g_check_sentinels = 0;
}

__asm__(
    ".text\n"
    ".type sentinel_loop_asm,@function\n"
    ".global sentinel_loop_asm\n"
    "sentinel_loop_asm:\n"
    "  pushq %rbp\n"
    "  pushq %rbx\n"
    "  pushq %r12\n"
    "  pushq %r13\n"
    "  pushq %r14\n"
    "  pushq %r15\n"
    "  subq $8, %rsp\n"
    "  movq %rdi, %rbp\n"
    "  movabsq $0x1111111111111111, %r12\n"
    "  movabsq $0x2222222222222222, %r13\n"
    "  movabsq $0x3333333333333333, %r14\n"
    "  movabsq $0x4444444444444444, %r15\n"
    "  call host_signal_ready@PLT\n"
    "1:\n"
    "  call guest_getpid_call@PLT\n"
    "  decq %rbp\n"
    "  jnz 1b\n"
    "  call host_signal_done@PLT\n"
    "  call guest_clear_sentinel_check@PLT\n"
    "  addq $8, %rsp\n"
    "  popq %r15\n"
    "  popq %r14\n"
    "  popq %r13\n"
    "  popq %r12\n"
    "  popq %rbx\n"
    "  popq %rbp\n"
    "  xorl %eax, %eax\n"
    "  ret\n"
    ".size sentinel_loop_asm, .-sentinel_loop_asm\n");

extern int sentinel_loop_asm(long iters);

static void sigusr1_handler(int sig, siginfo_t* info, void* uctx)
{
    (void)sig;
    (void)info;
    ucontext_t* uc = (ucontext_t*)uctx;
    uint64_t fl = (uint64_t)uc->uc_mcontext.gregs[REG_EFL];
    if (g_check_sentinels) {
        uint64_t r12 = (uint64_t)uc->uc_mcontext.gregs[REG_R12];
        uint64_t r13 = (uint64_t)uc->uc_mcontext.gregs[REG_R13];
        uint64_t r14 = (uint64_t)uc->uc_mcontext.gregs[REG_R14];
        uint64_t r15 = (uint64_t)uc->uc_mcontext.gregs[REG_R15];
        if (r12 != g_expect[0] || r13 != g_expect[1] ||
            r14 != g_expect[2] || r15 != g_expect[3])
            g_bad++;
        if ((fl & 0x400u) != 0) /* DF must remain clear */
            g_bad++;
    }
    g_flags = fl;
    g_count++;
}

static void segv_handler(int sig, siginfo_t* info, void* uctx)
{
    (void)sig;
    (void)info;
    ucontext_t* uc = (ucontext_t*)uctx;
    g_saved_flags = (uint64_t)uc->uc_mcontext.gregs[REG_EFL];
    g_saved_r10 = (uint64_t)uc->uc_mcontext.gregs[REG_R10];
    g_saved_r12 = (uint64_t)uc->uc_mcontext.gregs[REG_R12];
    g_saved_r13 = (uint64_t)uc->uc_mcontext.gregs[REG_R13];
    g_saved_r14 = (uint64_t)uc->uc_mcontext.gregs[REG_R14];
    g_saved_r15 = (uint64_t)uc->uc_mcontext.gregs[REG_R15];
    g_sig_seen++;
    siglongjmp(g_jmp, 1);
}

int signal_loop(int iters)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sigusr1_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0)
        return -1;
    g_count = 0;
    g_flags = 0;
    for (int i = 0; i < iters; ++i) {
        __asm__ volatile(
            "movl $0xffffffff, %%eax\n\t"
            "addl $1, %%eax\n\t"
            "cmpl $1, %%eax\n\t"
            ::: "eax", "cc");
        if (raise(SIGUSR1) != 0)
            return -2;
    }
    if (g_count <= 0)
        return -3;
    return (int)g_count;
}

int sync_flags_test(uint32_t want)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, NULL) != 0)
        return -1;
    g_sig_seen = 0;
    g_saved_flags = 0;
    if (sigsetjmp(g_jmp, 1) == 0) {
        uint32_t in_flags = want;
        __asm__ volatile(
            "movl %%eax, %%r11d\n\t"
            "pushq %%r11\n\t"
            "popfq\n\t"
            "movabsq $0x1010101010101010, %%r10\n\t"
            "movabsq $0x1111111111111111, %%r12\n\t"
            "movabsq $0x2222222222222222, %%r13\n\t"
            "movabsq $0x3333333333333333, %%r14\n\t"
            "movabsq $0x4444444444444444, %%r15\n\t"
            "movq $0, %%rbx\n\t"
            "movq (%%rbx), %%r11\n\t"
            : "+a"(in_flags)
            :
            : "rbx", "r10", "r11", "r12", "r13", "r14", "r15", "memory");
        return 0;
    }
    uint32_t mask = 0x8d5u;
    if (g_sig_seen != 1)
        return 0;
    if (((uint32_t)g_saved_flags & mask) != (want & mask))
        return 0;
    if (g_saved_r10 != 0x1010101010101010ULL ||
        g_saved_r12 != 0x1111111111111111ULL ||
        g_saved_r13 != 0x2222222222222222ULL ||
        g_saved_r14 != 0x3333333333333333ULL ||
        g_saved_r15 != 0x4444444444444444ULL)
        return 0;
    return 1;
}

int async_sentinel_test(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sigusr1_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0)
        return -1;
    g_expect[0] = 0x1111111111111111ULL;
    g_expect[1] = 0x2222222222222222ULL;
    g_expect[2] = 0x3333333333333333ULL;
    g_expect[3] = 0x4444444444444444ULL;
    g_count = 0;
    g_bad = 0;
    g_check_sentinels = 1;
    sentinel_loop_asm(50000);
    if (g_count <= 0 || g_bad != 0)
        return -4;
    return (int)g_count;
}
