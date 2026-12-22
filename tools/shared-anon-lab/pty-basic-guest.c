/* Minimal Unix98 PTY smoke test, without libc or an X server. */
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
    long master = C(2, "/dev/ptmx", 0402, 0);
    if (master < 0) { SAY("SHARED_LAB FAIL open_ptmx\n"); goto out; }
    int number = -1, unlock = 0;
    if (C(16, master, 0x80045430u, &number) != 0 || number < 0 || number > 999) {
        SAY("SHARED_LAB FAIL tiocgptn\n"); goto out;
    }
    if (C(16, master, 0x40045431u, &unlock) != 0) {
        SAY("SHARED_LAB FAIL unlockpt\n"); goto out;
    }
    char name[16] = "/dev/pts/";
    int pos = 9;
    if (number >= 100) name[pos++] = '0' + number / 100;
    if (number >= 10) name[pos++] = '0' + (number / 10) % 10;
    name[pos++] = '0' + number % 10;
    name[pos] = 0;
    long slave = C(2, name, 0402, 0);
    if (slave < 0) { SAY("SHARED_LAB FAIL open_slave\n"); goto out; }
    if (C(1, slave, "Z", 1) != 1) { SAY("SHARED_LAB FAIL write_slave\n"); goto out; }
    char ch = 0;
    if (C(0, master, &ch, 1) != 1 || ch != 'Z') {
        SAY("SHARED_LAB FAIL read_master\n"); goto out;
    }
    SAY("SHARED_LAB PASS\n");
out:
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
