/* Verify YMM upper halves also survive a signal when AVX is usable. */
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
static const uint8_t expected[32] __attribute__((aligned(32))) = {
    1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
    17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32
};
static uint8_t observed[32] __attribute__((aligned(32)));
static volatile int handled;
__attribute__((naked)) static void restorer(void)
{
    __asm__ volatile("mov $15, %rax; syscall; ud2");
}
static void handler(int sig)
{
    (void)sig;
    __asm__ volatile("vpxor %%ymm15, %%ymm15, %%ymm15" ::: "memory");
    handled = 1;
}
__attribute__((force_align_arg_pointer)) void _start(void)
{
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if ((c & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) {
        SAY("SHARED_LAB SKIP avx_unavailable\n");
        goto out;
    }
    uint32_t lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    if ((lo & 7) != 7) {
        SAY("SHARED_LAB SKIP avx_disabled\n");
        goto out;
    }
    struct {
        void (*handler)(int);
        unsigned long flags;
        void (*restorer)(void);
        unsigned long mask;
    } action = {handler, 0x04000000UL, restorer, 0};
    if (call6(13, 10, (long)&action, 0, 8, 0, 0) != 0) {
        SAY("SHARED_LAB FAIL sigaction\n");
        goto out;
    }
    long pid = C(39, 0, 0, 0);
    __asm__ volatile("vmovdqu %0, %%ymm15" :: "m"(expected) : "memory");
    long rc = C(62, pid, 10, 0);
    __asm__ volatile("vmovdqu %%ymm15, %0" : "=m"(observed));
    if (rc != 0 || !handled) {
        SAY("SHARED_LAB FAIL signal_delivery\n");
        goto out;
    }
    for (unsigned i = 0; i < sizeof(expected); i++)
        if (observed[i] != expected[i]) {
            SAY("SHARED_LAB FAIL signal_ymm_restore\n");
            goto out;
        }
    SAY("SHARED_LAB PASS\n");
out:
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
