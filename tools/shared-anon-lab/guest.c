/* x86-64 Linux syscall ABI; deliberately no runtime or libc. */
#include <stddef.h>
#include <stdint.h>

static long call(long n, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result)
                     : "a"(n), "D"(a), "S"(b), "d"(c),
                       "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return result;
}

#define SAY(s) ((void)call(1, 1, (long)(s), sizeof(s) - 1, 0, 0, 0))
#define PAGE 4096

static void hex(unsigned long v)
{
    char buf[] = "0x0000000000000000\n";
    for (int i = 17; i >= 2; --i) {
        buf[i] = "0123456789abcdef"[v & 15];
        v >>= 4;
    }
    (void)call(1, 1, (long)buf, sizeof(buf) - 1, 0, 0, 0);
}

static int failed(long v) { return (unsigned long)v >= (unsigned long)-4095; }
static long map(void) { return call(9, 0, PAGE, 3, 0x21, -1, 0); }
static int zero(volatile unsigned char *p)
{
    for (int i = 0; i < PAGE; ++i)
        if (p[i] != 0) return 0;
    return 1;
}

/* The ELF entry is not called like an ordinary C function. */
__attribute__((force_align_arg_pointer)) void _start(void)
{
    long fd = call(2, (long)"/dev/console", 2, 0, 0, 0, 0);
    if (fd >= 0) (void)call(33, fd, 1, 0, 0, 0, 0);
    SAY("SHARED_LAB START\n");
    SAY("SHARED_LAB mmap A begin\n");
    long a = map();
    if (failed(a)) { SAY("SHARED_LAB FAIL mmap A errno "); hex(-a); goto end; }
    SAY("SHARED_LAB mmap A addr "); hex(a);
    SAY("SHARED_LAB zero A begin\n");
    volatile unsigned char *pa = (void *)(uintptr_t)a;
    if (!zero(pa)) { SAY("SHARED_LAB FAIL zero A\n"); goto end; }
    SAY("SHARED_LAB zero A ok\n");
    SAY("SHARED_LAB write A begin\n");
    for (int i = 0; i < PAGE; ++i) pa[i] = (unsigned char)(i * 13 + 7);
    for (int i = 0; i < PAGE; ++i)
        if (pa[i] != (unsigned char)(i * 13 + 7)) {
            SAY("SHARED_LAB FAIL write A\n"); goto end;
        }
    SAY("SHARED_LAB write A ok\n");
    SAY("SHARED_LAB mmap B begin\n");
    long b = map();
    if (failed(b)) { SAY("SHARED_LAB FAIL mmap B errno "); hex(-b); goto end; }
    SAY("SHARED_LAB mmap B addr "); hex(b);
    if (a + PAGE == b || b + PAGE == a)
        SAY("SHARED_LAB mappings adjacent\n");
    else
        SAY("SHARED_LAB mappings not adjacent (allowed)\n");
    volatile unsigned char *pb = (void *)(uintptr_t)b;
    SAY("SHARED_LAB zero B begin\n");
    if (!zero(pb)) { SAY("SHARED_LAB FAIL zero B\n"); goto end; }
    for (int i = 0; i < PAGE; ++i) pb[i] = (unsigned char)(i * 17 + 3);
    for (int i = 0; i < PAGE; ++i)
        if (pa[i] != (unsigned char)(i * 13 + 7) ||
            pb[i] != (unsigned char)(i * 17 + 3)) {
            SAY("SHARED_LAB FAIL independent mappings\n"); goto end;
        }
    SAY("SHARED_LAB independent mappings ok\n");
    SAY("SHARED_LAB munmap A begin\n");
    if (call(11, a, PAGE, 0, 0, 0, 0) != 0) {
        SAY("SHARED_LAB FAIL munmap A\n"); goto end;
    }
    SAY("SHARED_LAB remap begin\n");
    long c = map();
    if (failed(c)) { SAY("SHARED_LAB FAIL remap errno "); hex(-c); goto end; }
    SAY("SHARED_LAB remap addr "); hex(c);
    SAY("SHARED_LAB zero remap begin\n");
    volatile unsigned char *pc = (void *)(uintptr_t)c;
    if (!zero(pc)) { SAY("SHARED_LAB FAIL zero remap\n"); goto end; }
    for (int i = 0; i < PAGE; ++i)
        if (pb[i] != (unsigned char)(i * 17 + 3)) {
            SAY("SHARED_LAB FAIL B after remap\n"); goto end;
        }
    SAY("SHARED_LAB zero remap and B ok\n");
    SAY("SHARED_LAB PASS\n");
end:
    (void)call(60, 0, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
