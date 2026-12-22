/* Freestanding guest regression: anonymous JIT reserve, write, execute, rewrite. */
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

__attribute__((force_align_arg_pointer)) void _start(void)
{
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
    long raw = call6(9, 0, 3 * 4096, 0, 0x22, -1, 0);
    if (raw < 0) { SAY("SHARED_LAB FAIL mmap\n"); goto out; }
    unsigned char *p = (unsigned char *)(uintptr_t)raw + 4096;
    if (C(10, p, 4096, 3) != 0) { SAY("SHARED_LAB FAIL rw\n"); goto out; }
    p[0] = 0xb8; p[1] = 42; p[2] = p[3] = p[4] = 0; p[5] = 0xc3;
    if (C(10, p, 4096, 5) != 0) { SAY("SHARED_LAB FAIL rx\n"); goto out; }
    if (((int (*)(void))p)() != 42) { SAY("SHARED_LAB FAIL first\n"); goto out; }
    if (C(10, p, 4096, 3) != 0) { SAY("SHARED_LAB FAIL rw2\n"); goto out; }
    p[1] = 73;
    if (C(10, p, 4096, 5) != 0) { SAY("SHARED_LAB FAIL rx2\n"); goto out; }
    if (((int (*)(void))p)() != 73) { SAY("SHARED_LAB FAIL rewrite\n"); goto out; }
    if (C(11, raw, 3 * 4096, 0) != 0) { SAY("SHARED_LAB FAIL munmap\n"); goto out; }
    SAY("SHARED_LAB PASS\n");
out:
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
