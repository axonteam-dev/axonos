/* The writable PT_LOAD ends exactly at a page boundary. */
static volatile unsigned char payload[24] __attribute__((aligned(1))) = { 0x37, 0x81, 0x42 };
static long call3(long n, long a, long b, long c)
{
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return result;
}
__attribute__((force_align_arg_pointer)) void _start(void)
{
    long console = call3(2, (long)"/dev/console", 2, 0);
    if (console >= 0) call3(33, console, 1, 0);
    if (payload[0] != 0x37 || payload[1] != 0x81 || payload[2] != 0x42) {
        static const char fail[] = "SHARED_LAB FAIL ELF data\n";
        call3(1, 1, (long)fail, sizeof(fail) - 1);
        call3(60, 1, 0, 0);
    }
    static const char pass[] = "SHARED_LAB PASS\n";
    call3(1, 1, (long)pass, sizeof(pass) - 1);
    call3(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
