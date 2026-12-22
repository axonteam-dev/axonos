/* Verify mincore reports an unmapped page as ENOMEM without mapping it. */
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
__attribute__((force_align_arg_pointer)) void _start(void)
{
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
    unsigned char resident = 0xff;
    if (C(27, 0x10000, 4096, &resident) != -12)
        SAY("SHARED_LAB FAIL mincore_unmapped\n");
    else
        SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
