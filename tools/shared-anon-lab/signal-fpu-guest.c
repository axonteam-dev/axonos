/* Signal handlers may modify XMM registers without changing interrupted state. */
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
static volatile int handled;
static volatile int nested_ok, inner_seen;
static uint8_t nested_value[16] __attribute__((aligned(16)));
static const uint8_t expected[16] __attribute__((aligned(16))) = {
    0x10,0x21,0x32,0x43,0x54,0x65,0x76,0x87,
    0x98,0xa9,0xba,0xcb,0xdc,0xed,0xfe,0x0f
};
static uint8_t observed[16] __attribute__((aligned(16)));
#ifdef AXON_TEST_ALTSTACK
static uint8_t alt_stack[16384] __attribute__((aligned(16)));
#endif
__attribute__((naked)) static void restorer(void)
{
    __asm__ volatile("mov $15, %rax; syscall; ud2");
}
static void handler(int sig)
{
    if (sig == 12) {
        __asm__ volatile("pxor %%xmm15, %%xmm15" ::: "xmm15");
        inner_seen = 1;
        return;
    }
    __asm__ volatile("pcmpeqd %%xmm15, %%xmm15" ::: "xmm15");
    long pid = C(39, 0, 0, 0);
    long rc = C(62, pid, 12, 0);
    __asm__ volatile("movdqu %%xmm15, %0" : "=m"(nested_value));
    nested_ok = rc == 0 && inner_seen;
    for (unsigned i = 0; i < sizeof(nested_value); i++)
        if (nested_value[i] != 0xff) nested_ok = 0;
    __asm__ volatile("pxor %%xmm15, %%xmm15" ::: "xmm15");
    handled = 1;
}
__attribute__((force_align_arg_pointer)) void _start(void)
{
    struct {
        void (*handler)(int);
        unsigned long flags;
        void (*restorer)(void);
        unsigned long mask;
    } action = {handler, 0x04000000UL, restorer, 0};
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
#ifdef AXON_TEST_ALTSTACK
    struct {
        void *sp;
        int flags;
        unsigned int padding;
        unsigned long size;
    } alt = {alt_stack, 0, 0, sizeof(alt_stack)};
    if (C(131, &alt, 0, 0) != 0) {
        SAY("SHARED_LAB FAIL sigaltstack\n");
        goto out;
    }
    action.flags |= 0x08000000UL; /* SA_ONSTACK */
#endif
    if (call6(13, 10, (long)&action, 0, 8, 0, 0) != 0 ||
        call6(13, 12, (long)&action, 0, 8, 0, 0) != 0) {
        SAY("SHARED_LAB FAIL sigaction\n");
        goto out;
    }
    long pid = C(39, 0, 0, 0);
    __asm__ volatile("movdqu %0, %%xmm15" :: "m"(expected) : "xmm15");
    long rc = C(62, pid, 10, 0);
    __asm__ volatile("movdqu %%xmm15, %0" : "=m"(observed));
    if (rc != 0 || !handled || !nested_ok) {
        SAY("SHARED_LAB FAIL signal_delivery\n");
        goto out;
    }
    for (unsigned i = 0; i < sizeof(expected); i++) {
        if (observed[i] != expected[i]) {
            SAY("SHARED_LAB FAIL signal_xmm_restore\n");
            goto out;
        }
    }
    SAY("SHARED_LAB PASS\n");
out:
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
