/* Private file modifications must survive mremap(MREMAP_MAYMOVE). */
#include <stdint.h>
#ifndef FIXTURE_PATH
#define FIXTURE_PATH "/jit-fixture"
#endif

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
    long fd = C(2, FIXTURE_PATH, 0, 0);
    if (fd < 0) { SAY("SHARED_LAB FAIL open\n"); goto out; }
    long addr = call6(9, 0, 4 * 4096, 0, 0x22, -1, 0);
    if (addr < 0) { SAY("SHARED_LAB FAIL reserve\n"); goto out; }
    if (call6(9, addr, 8192, 3, 0x12, fd, 0) != addr) {
        SAY("SHARED_LAB FAIL mmap\n"); goto out;
    }
    volatile unsigned char *p = (volatile unsigned char *)(uintptr_t)addr;
    if (p[0] != 0x41) { SAY("SHARED_LAB FAIL initial\n"); goto out; }
    p[0] = 0x5a;
    /* The adjacent PROT_NONE reservation forces a move. */
    long moved = call6(25, addr, 8192, 12288, 1, 0, 0);
    if (moved < 0 || moved == addr) { SAY("SHARED_LAB FAIL move\n"); goto out; }
    volatile unsigned char *q = (volatile unsigned char *)(uintptr_t)moved;
    if (q[0] != 0x5a) { SAY("SHARED_LAB FAIL private_data\n"); goto out; }
    if (q[4096] != 0x42 || q[8192] != 0x43) {
        SAY("SHARED_LAB FAIL file_data\n"); goto out;
    }
    long original = call6(9, 0, 4096, 1, 0x02, fd, 0);
    if (original < 0 || *(volatile unsigned char *)(uintptr_t)original != 0x41) {
        SAY("SHARED_LAB FAIL backing_modified\n"); goto out;
    }
    long region = call6(9, 0, 3 * 4096, 0, 0x22, -1, 0);
    if (region < 0 || call6(9, region, 4096, 1, 0x12, fd, 0) != region ||
        C(11, region + 4096, 8192, 0) != 0) {
        SAY("SHARED_LAB FAIL inplace_setup\n"); goto out;
    }
    long grown = call6(25, region, 4096, 12288, 0, 0, 0);
    if (grown != region) { SAY("SHARED_LAB FAIL inplace_grow\n"); goto out; }
    volatile unsigned char *r = (volatile unsigned char *)(uintptr_t)grown;
    if (r[0] != 0x41 || r[4096] != 0x42 || r[8192] != 0x43) {
        SAY("SHARED_LAB FAIL inplace_file_data\n"); goto out;
    }
    SAY("SHARED_LAB PASS\n");
out:
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
