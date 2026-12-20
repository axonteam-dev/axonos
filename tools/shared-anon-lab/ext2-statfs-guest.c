/* Disposable VM: exercise mount(2), statfs(2), fstatfs(2), and EROFS. */
#include <stdint.h>
struct statfs_data {
    long type, bsize;
    uint64_t blocks, bfree, bavail, files, ffree, fsid;
    long namelen, frsize, flags, spare[4];
};
static long call6(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(c),
                     "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return ret;
}
#define C(n,a,b,c) call6(n,(long)(a),(long)(b),(long)(c),0,0,0)
#define SAY(s) ((void)C(1,1,s,sizeof(s)-1))
__attribute__((force_align_arg_pointer)) void _start(void) {
    long con = C(2, "/dev/console", 2, 0);
    if (con >= 0) C(33, con, 1, 0);
    C(83, "/mnt/check", 0755, 0);
    long r = call6(165, (long)"/dev/sda", (long)"/mnt/check", (long)"ext2", 1, 0, 0);
    if (r < 0) { SAY("SHARED_LAB FAIL mount\n"); goto out; }
    struct statfs_data a = {0}, b = {0};
    long fd = C(2, "/mnt/check", 0, 0);
    if (fd < 0 || C(137, "/mnt/check", &a, 0) < 0 || C(138, fd, &b, 0) < 0 ||
        a.type != 0xef53 || a.bsize != 4096 || a.blocks < 7000 ||
        a.blocks > 8192 || !a.bfree || a.bavail > a.bfree ||
        a.files == 0 || a.type != b.type || a.blocks != b.blocks ||
        !(a.flags & 1) || !(b.flags & 1)) {
        SAY("SHARED_LAB FAIL statfs\n"); goto out;
    }
    if (C(2, "/mnt/check/prohibited", 0101, 0644) != -30) {
        SAY("SHARED_LAB FAIL readonly\n"); goto out;
    }
    if (C(74, fd, 0, 0) < 0) {
        SAY("SHARED_LAB FAIL fsync\n"); goto out;
    }
    C(3, fd, 0, 0);
    if (C(166, "/mnt/check", 0, 0) < 0) {
        SAY("SHARED_LAB FAIL unmount\n"); goto out;
    }
    SAY("SHARED_LAB PASS\n");
out:
    C(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
