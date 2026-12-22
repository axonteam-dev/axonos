/* A null fpstate in a modified ucontext restores the initial FPU state. */
#include <stdint.h>
static long call6(long n, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c),
                     "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return result;
}
#define C(n,a,b,c) call6(n,(long)(a),(long)(b),(long)(c),0,0,0)
#define SAY(s) ((void)C(1,1,s,sizeof(s)-1))
static uint8_t observed[16] __attribute__((aligned(16)));
static volatile int handled;
__attribute__((naked)) static void restorer(void)
{
    __asm__ volatile("mov $15, %rax; syscall; ud2");
}
static void handler(int sig, void *info, void *context)
{
    (void)sig; (void)info;
    /* x86-64 Linux ucontext_t: mcontext.fpregs at byte 224. */
    *(uint64_t *)((uint8_t *)context + 224) = 0;
    __asm__ volatile("pcmpeqd %%xmm15, %%xmm15" ::: "xmm15");
    handled = 1;
}
__attribute__((force_align_arg_pointer)) void _start(void)
{
    struct {
        void (*handler)(int, void *, void *);
        unsigned long flags;
        void (*restorer)(void);
        unsigned long mask;
    } action = {handler, 0x04000004UL, restorer, 0};
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
    if (call6(13, 10, (long)&action, 0, 8, 0, 0) != 0) {
        SAY("SHARED_LAB FAIL sigaction\n");
        goto out;
    }
    long pid = C(39, 0, 0, 0);
    if (C(62, pid, 10, 0) != 0 || !handled) {
        SAY("SHARED_LAB FAIL signal_delivery\n");
        goto out;
    }
    __asm__ volatile("movdqu %%xmm15, %0" : "=m"(observed));
    for (unsigned i = 0; i < sizeof(observed); i++)
        if (observed[i] != 0) {
            SAY("SHARED_LAB FAIL signal_fp_reset\n");
            goto out;
        }
    SAY("SHARED_LAB PASS\n");
out:
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
