/* Verify getdents64 inode/type matches lstat for upper-layer hard links and symlinks. */
#include <stdint.h>
#include <sys/stat.h>
struct dirent64 {
    uint64_t ino;
    int64_t off;
    uint16_t reclen;
    uint8_t type;
    char name[];
} __attribute__((packed));
static long call6(long n, long a, long b, long c, long d, long e, long f) {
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
static int equal(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
__attribute__((force_align_arg_pointer)) void _start(void) {
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
    if (C(83, "/probe", 0755, 0) < 0) goto fail;
    long fd = C(2, "/probe/a", 0101, 0644); /* O_WRONLY|O_CREAT */
    if (fd < 0) goto fail;
    C(3, fd, 0, 0);
    if (C(86, "/probe/a", "/probe/hard", 0) < 0 ||
        C(88, "a", "/probe/link", 0) < 0) goto fail;
    struct stat a, h, l;
    if (call6(262, -100, (long)"/probe/a", (long)&a, 0x100, 0, 0) < 0 ||
        call6(262, -100, (long)"/probe/hard", (long)&h, 0x100, 0, 0) < 0 ||
        call6(262, -100, (long)"/probe/link", (long)&l, 0x100, 0, 0) < 0 ||
        a.st_ino != h.st_ino || a.st_ino == l.st_ino) goto fail;
    long dir = C(2, "/probe", 0, 0);
    if (dir < 0) goto fail;
    unsigned seen = 0;
    for (;;) {
        char buffer[1024];
        long count = C(217, dir, buffer, sizeof(buffer));
        if (count < 0) goto fail;
        if (!count) break;
        for (long off = 0; off < count;) {
            struct dirent64 *d = (struct dirent64 *)(buffer + off);
            if (d->reclen < 20 || off + d->reclen > count) goto fail;
            if (equal(d->name, "a")) {
                if (d->ino != a.st_ino || d->type != 8) goto fail;
                seen |= 1;
            } else if (equal(d->name, "hard")) {
                if (d->ino != h.st_ino || d->type != 8) goto fail;
                seen |= 2;
            } else if (equal(d->name, "link")) {
                if (d->ino != l.st_ino || d->type != 10) goto fail;
                seen |= 4;
            }
            off += d->reclen;
        }
    }
    if (seen != 7) goto fail;
    SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
fail:
    SAY("SHARED_LAB FAIL overlay dirent\n");
    C(60, 1, 0, 0);
    for (;;) __asm__ volatile("pause");
}
