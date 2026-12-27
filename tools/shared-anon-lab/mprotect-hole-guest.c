/* mprotect must not create anonymous mappings across an unmapped hole. */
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
    long addr = call6(9, 0, 3 * 4096, 3, 0x22, -1, 0);
    if (addr < 0) { SAY("SHARED_LAB FAIL mmap\n"); goto out; }
    volatile unsigned char *p = (volatile unsigned char *)(uintptr_t)addr;
    p[0] = 0x41; p[8192] = 0x43;
    if (C(11, addr + 4096, 4096, 0) != 0) { SAY("SHARED_LAB FAIL unmap\n"); goto out; }
    if (C(10, addr, 3 * 4096, 1) != -12) { SAY("SHARED_LAB FAIL mprotect_hole\n"); goto out; }
    if (p[0] != 0x41 || p[8192] != 0x43) { SAY("SHARED_LAB FAIL data\n"); goto out; }
    unsigned char resident = 0;
    if (C(27, addr + 4096, 4096, &resident) != -12) {
        SAY("SHARED_LAB FAIL hole_filled\n"); goto out;
    }
    SAY("SHARED_LAB PASS\n");
out:
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
