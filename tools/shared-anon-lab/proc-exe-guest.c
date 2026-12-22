/* Exercise proc/self/exe after an exec through a relative symlink. */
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
static void finish(int code)
{
    C(60, code, 0, 0);
    for (;;) __asm__ volatile("pause");
}
__attribute__((used)) static void main_entry(long argc)
{
    if (argc > 1) {
        char path[128];
        const char expected[] = "/usr/lib/firefox-esr/firefox-esr";
        long n = C(89, "/proc/self/exe", path, sizeof(path));
        if (n > 0 && n <= (long)sizeof(path)) {
            SAY("PROC_EXE actual=");
            C(1, 1, path, n);
            SAY("\n");
        }
        if (n != (long)(sizeof(expected) - 1)) finish(2);
        for (long i = 0; i < n; i++)
            if (path[i] != expected[i]) finish(3);
        n = call6(267, -100, (long)"/proc/self/exe", (long)path, 8, 0, 0);
        if (n != 8) finish(5);
        for (long i = 0; i < n; i++)
            if (path[i] != expected[i]) finish(5);
        finish(0);
    }
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
    long pid = C(57, 0, 0, 0);
    if (pid == 0) {
        const char *args[] = {"/usr/bin/firefox-esr", "check", 0};
        const char *env[] = {0};
        C(59, args[0], args, env);
        finish(4);
    }
    int status = -1;
    if (pid > 0 && call6(61, pid, (long)&status, 0, 0, 0, 0) == pid && status == 0)
        SAY("SHARED_LAB PASS\n");
    else if (status == (2 << 8))
        SAY("SHARED_LAB FAIL proc_exe_length_or_read\n");
    else if (status == (3 << 8))
        SAY("SHARED_LAB FAIL proc_exe_target\n");
    else if (status == (4 << 8))
        SAY("SHARED_LAB FAIL proc_exe_exec\n");
    else if (status == (5 << 8))
        SAY("SHARED_LAB FAIL proc_exe_readlinkat_short\n");
    else
        SAY("SHARED_LAB FAIL proc_exe_symlink\n");
    finish(0);
}
__asm__(".global _start\n"
        "_start:\n"
        "mov (%rsp), %rdi\n"
        "and $-16, %rsp\n"
        "call main_entry\n"
        "ud2\n");
