/* Regression for newfstatat(AT_SYMLINK_NOFOLLOW) on library sonames. */
#include <stdint.h>
#include <sys/stat.h>

static long call6(long n, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b),
                     "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return result;
}
#define SAY(s) ((void)call6(1, 1, (long)(s), sizeof(s) - 1, 0, 0, 0))

__attribute__((force_align_arg_pointer)) void _start(void)
{
    long console = call6(2, (long)"/dev/console", 2, 0, 0, 0, 0);
    if (console >= 0)
        (void)call6(33, console, 1, 0, 0, 0, 0);
    long fd = call6(2, (long)"/target", 0101, 0600, 0, 0, 0);
    struct stat st;
    if (fd < 0 ||
        call6(88, (long)"/target", (long)"/libsample.so.1", 0, 0, 0, 0) != 0 ||
        call6(262, -100, (long)"/libsample.so.1", (long)&st, 0x100, 0, 0) != 0 ||
        (st.st_mode & 0170000) != 0120000 ||
        call6(262, -100, (long)"/libsample.so.1", (long)&st, 0, 0, 0) != 0 ||
        (st.st_mode & 0170000) != 0100000) {
        SAY("SHARED_LAB FAIL soname lstat\n");
        (void)call6(60, 1, 0, 0, 0, 0, 0);
        for (;;) __asm__ volatile("pause");
    }
    SAY("SHARED_LAB PASS\n");
    (void)call6(60, 0, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
