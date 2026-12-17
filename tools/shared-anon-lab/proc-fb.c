/* /proc/fb guest probe for a VM with a registered framebuffer. */
#include <stddef.h>
static long call3(long n, long a, long b, long c)
{
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return result;
}
#define SAY(s) ((void)call3(1, 1, (long)(s), sizeof(s) - 1))
__attribute__((force_align_arg_pointer)) void _start(void)
{
    long fd = call3(2, (long)"/dev/console", 2, 0);
    if (fd >= 0) (void)call3(33, fd, 1, 0);
    fd = call3(2, (long)"/proc/fb", 0, 0);
    char b[16];
    long n = fd < 0 ? -1 : call3(0, fd, (long)b, sizeof(b));
    static const char expected[] = "0 axonfb\n";
    int ok = n == (long)(sizeof(expected) - 1);
    for (unsigned i = 0; ok && i < sizeof(expected) - 1; i++)
        if (b[i] != expected[i]) ok = 0;
    if (ok) SAY("SHARED_LAB PASS\n");
    else SAY("SHARED_LAB FAIL proc fb\n");
    (void)call3(60, ok ? 0 : 1, 0, 0);
    for (;;) __asm__ volatile("pause");
}
