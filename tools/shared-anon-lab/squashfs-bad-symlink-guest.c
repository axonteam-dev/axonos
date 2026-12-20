/* Accessing malformed SquashFS symlink metadata must not exhaust the heap. */
static long call3(long n, long a, long b, long c) {
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return result;
}
#define C(n,a,b,c) call3(n,(long)(a),(long)(b),(long)(c))
#define SAY(s) ((void)C(1,1,s,sizeof(s)-1))
__attribute__((force_align_arg_pointer)) void _start(void) {
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
    char target[256];
    if (C(89, "/badlink", target, sizeof(target)) >= 0) goto fail;
    long fd = C(2, "/tmp/after-badlink", 0101, 0644);
    if (fd < 0 || C(1, fd, "ok", 2) != 2) goto fail;
    SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
fail:
    SAY("SHARED_LAB FAIL malformed squashfs symlink\n");
    C(60, 1, 0, 0);
    for (;;) __asm__ volatile("pause");
}
