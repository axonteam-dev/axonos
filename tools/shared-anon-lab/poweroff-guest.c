/* Disposable VM: request Linux-compatible poweroff through reboot(2). */
static long call3(long n, long a, long b, long c) {
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return result;
}
__attribute__((force_align_arg_pointer)) void _start(void) {
    long fd = call3(2, (long)"/dev/console", 2, 0);
    if (fd >= 0) (void)call3(33, fd, 1, 0);
    static const char message[] = "POWER_LAB REQUEST\n";
    (void)call3(1, 1, (long)message, sizeof(message) - 1);
    (void)call3(169, 0xfee1deadU, 672274793, 0x4321fedcU);
    for (;;) __asm__ volatile("pause");
}
