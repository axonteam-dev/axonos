/* Fail-closed low-address reads, each isolated in a child process. */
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

static int must_fault(unsigned long addr)
{
    long pid = C(57, 0, 0, 0); /* fork */
    if (pid < 0) return 0;
    if (pid == 0) {
        __asm__ volatile("movb (%0), %%al" :: "r"(addr) : "rax", "memory");
        C(60, 0, 0, 0);
        for (;;) __asm__ volatile("pause");
    }
    int status = 0;
    long waited = call6(61, pid, (long)&status, 0, 0, 0, 0); /* wait4 */
    return waited == pid && (status & 0x7f) == 11;
}

__attribute__((force_align_arg_pointer)) void _start(void)
{
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
    if (!must_fault(0)) SAY("SHARED_LAB FAIL null_read\n");
    else if (!must_fault(0x10000)) SAY("SHARED_LAB FAIL low_read\n");
    else if (!must_fault(0x1fffff)) SAY("SHARED_LAB FAIL low_end_read\n");
    else SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
