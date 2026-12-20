/* Distinguish an installed disk init from an unintended live-root fallback. */
static long call3(long n, long a, long b, long c) {
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return result;
}
#if defined(ROOT_PROBE_DISK) && (defined(ROOT_PROBE_MMAP) || defined(ROOT_PROBE_OPEN_UNLINK) || defined(ROOT_PROBE_PRIVATE_UNLINK) || defined(ROOT_PROBE_IO_CONTENTION))
static long call6(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c),
                     "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return result;
}
#endif
__attribute__((force_align_arg_pointer)) void _start(void) {
    long fd = call3(2, (long)"/dev/console", 2, 0);
    if (fd >= 0) (void)call3(33, fd, 1, 0);
#ifdef ROOT_PROBE_DISK
#ifdef ROOT_PROBE_IO_CONTENTION
    {
        long file = call3(2, (long)"/io-test", 0, 0);
        long children[3];
        int worker = 0;
        if (file < 0) goto io_contention_fail;
        for (int i = 0; i < 3; i++) {
            long pid = call3(57, 0, 0, 0);
            if (pid < 0) goto io_contention_fail;
            if (pid == 0) {
                worker = i + 1;
                break;
            }
            children[i] = pid;
        }
        for (int i = 0; i < 128; i++) {
            unsigned index = (unsigned)(i * 13 + worker * 7) % 64u;
            unsigned char buf[4096];
            long n = call6(17, file, (long)buf, sizeof(buf), index * 4096u, 0, 0);
            if (n != (long)sizeof(buf)) goto io_contention_fail;
            for (unsigned j = 0; j < sizeof(buf); j++)
                if (buf[j] != (unsigned char)index) goto io_contention_fail;
        }
        if (worker) {
            (void)call3(60, 0, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
        for (int i = 0; i < 3; i++) {
            int status = -1;
            if (call6(61, children[i], (long)&status, 0, 0, 0, 0) != children[i] ||
                status != 0)
                goto io_contention_fail;
        }
        (void)call3(3, file, 0, 0);
        goto io_contention_done;
io_contention_fail:
        {
            static const char failure[] = "SHARED_LAB FAIL concurrent file reads\n";
            (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
            (void)call3(60, 1, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
io_contention_done:;
    }
#endif
#ifdef ROOT_PROBE_DIRENTS
    {
        long dir = call3(2, (long)"/dent-test", 0, 0);
        if (dir < 0) goto dirents_fail;
        for (int pass = 0; pass < 2; pass++) {
          unsigned seen = 0;
          if (pass && call3(8, dir, 0, 0) != 0) goto dirents_fail;
          for (;;) {
            unsigned char buf[4096];
            long n = call3(217, dir, (long)buf, pass ? 32 : sizeof(buf));
            if (n < 0) goto dirents_fail;
            if (!n) break;
            for (long off = 0; off < n;) {
                if (n - off < 20) goto dirents_fail;
                unsigned reclen = (unsigned)buf[off + 16] |
                                  ((unsigned)buf[off + 17] << 8);
                if (reclen < 20 || reclen > (unsigned)(n - off))
                    goto dirents_fail;
                const char *name = (const char *)buf + off + 19;
                if (reclen >= 23 && name[0] == 'f' && name[1] >= '0' && name[1] <= '9' &&
                    name[2] >= '0' && name[2] <= '9' && name[3] == 0) {
                    unsigned index = (unsigned)(name[1] - '0') * 10u +
                                     (unsigned)(name[2] - '0');
                    if (index >= 20 || (seen & (1u << index)))
                        goto dirents_fail;
                    seen |= 1u << index;
                }
                off += reclen;
            }
          }
          if (seen != (1u << 20) - 1u) goto dirents_fail;
        }
        (void)call3(3, dir, 0, 0);
        dir = call3(2, (long)"/longdent", 0, 0);
        if (dir < 0) goto dirents_fail;
        {
            unsigned char small[32], large[4096];
            long n;
            do {
                n = call3(217, dir, (long)small, sizeof(small));
            } while (n > 0);
            if (n != -22) goto dirents_fail; /* EINVAL, not false EOF */
            n = call3(217, dir, (long)large, sizeof(large));
            if (n < 220 || large[19] != 'n' || large[19 + 199] != 'n' ||
                large[19 + 200] != 0)
                goto dirents_fail;
        }
        (void)call3(3, dir, 0, 0);
        dir = call3(2, (long)"/crossdent", 0, 0);
        if (dir < 0) goto dirents_fail;
        {
            unsigned char seen[75] = {0};
            unsigned total = 0;
            for (;;) {
                unsigned char buf[400];
                long n = call3(217, dir, (long)buf, sizeof(buf));
                if (n < 0) goto dirents_fail;
                if (!n) break;
                for (long off = 0; off < n;) {
                    if (n - off < 20) goto dirents_fail;
                    unsigned rec = (unsigned)buf[off + 16] |
                                   ((unsigned)buf[off + 17] << 8);
                    if (rec < 20 || rec > (unsigned)(n - off)) goto dirents_fail;
                    const char *name = (const char *)buf + off + 19;
                    if (rec >= 24 && name[0] == 'g' &&
                        name[1] >= '0' && name[1] <= '9' &&
                        name[2] >= '0' && name[2] <= '9' &&
                        name[3] >= '0' && name[3] <= '9' && name[4] == 0) {
                        unsigned index = (unsigned)(name[1] - '0') * 100u +
                                         (unsigned)(name[2] - '0') * 10u +
                                         (unsigned)(name[3] - '0');
                        if (index >= 600 || (seen[index / 8] & (1u << (index % 8))))
                            goto dirents_fail;
                        seen[index / 8] |= (unsigned char)(1u << (index % 8));
                        total++;
                    }
                    off += rec;
                }
            }
            if (total != 600) goto dirents_fail;
        }
        (void)call3(3, dir, 0, 0);
        goto dirents_done;
dirents_fail:
        {
            static const char failure[] = "SHARED_LAB FAIL ext2 getdents\n";
            (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
            (void)call3(60, 1, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
dirents_done:;
    }
#endif
#ifdef ROOT_PROBE_PRIVATE_UNLINK
    {
        long old = call3(2, (long)"/mapped-unlink", 0102, 0644);
        if (old < 0 || call3(1, old, (long)"mapped", 6) != 6)
            goto private_unlink_fail;
        long addr = call6(9, 0, 4096, 1, 2, old, 0);
        if (addr < 0 || call3(87, (long)"/mapped-unlink", 0, 0) != 0 ||
            call3(3, old, 0, 0) != 0)
            goto private_unlink_fail;
        volatile const char *p = (const char *)addr;
        if (p[0] != 'm' || p[5] != 'd' || call3(11, addr, 4096, 0) != 0)
            goto private_unlink_fail;
        (void)call3(162, 0, 0, 0);
        goto private_unlink_done;
private_unlink_fail:
        {
            static const char failure[] = "SHARED_LAB FAIL private unlink\n";
            (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
            (void)call3(60, 1, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
private_unlink_done:;
    }
#endif
#ifdef ROOT_PROBE_OPEN_UNLINK
    {
        long old = call3(2, (long)"/unlinked-open", 0102, 0644);
        if (old < 0 || call3(166, (long)"/", 0, 0) != -16 || /* EBUSY */
            call3(1, old, (long)"old", 3) != 3 ||
            call3(87, (long)"/unlinked-open", 0, 0) != 0)
            goto open_unlink_fail;
        long replacement = call3(2, (long)"/replacement", 0102, 0644);
        char data[3] = {0};
        if (replacement < 0 || call3(1, replacement, (long)"new", 3) != 3)
            goto open_unlink_fail;
        if (call6(17, old, (long)data, 3, 0, 0, 0) != 3 ||
            data[0] != 'o' || data[1] != 'l' || data[2] != 'd') {
            static const char detail[] = "open-unlink: old descriptor lost original contents\n";
            (void)call3(1, 1, (long)detail, sizeof(detail) - 1);
            goto open_unlink_fail;
        }
        if (call6(18, old, (long)"OLD", 3, 0, 0, 0) != 3 ||
            call6(17, replacement, (long)data, 3, 0, 0, 0) != 3 ||
            data[0] != 'n' || data[1] != 'e' || data[2] != 'w')
            goto open_unlink_fail;
        (void)call3(3, old, 0, 0);
        (void)call3(3, replacement, 0, 0);
        (void)call3(162, 0, 0, 0);
        goto open_unlink_done;
open_unlink_fail:
        {
            static const char failure[] = "SHARED_LAB FAIL open unlink\n";
            (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
            (void)call3(60, 1, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
open_unlink_done:;
    }
#endif
#ifdef ROOT_PROBE_SYMLINK
    {
        long out = call3(2, (long)"/symlink-target", 0101, 0644);
        if (out < 0 || call3(1, out, (long)"S", 1) != 1 ||
            call3(3, out, 0, 0) != 0 ||
            call3(88, (long)"symlink-target", (long)"/short-link", 0) != 0 ||
            call3(87, (long)"/short-link", 0, 0) != 0) {
            static const char failure[] = "SHARED_LAB FAIL symlink unlink\n";
            (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
            (void)call3(60, 1, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
        out = call3(2, (long)"/symlink-target", 0, 0);
        char byte = 0;
        if (out < 0 || call3(0, out, (long)&byte, 1) != 1 || byte != 'S') {
            static const char failure[] = "SHARED_LAB FAIL symlink target\n";
            (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
            (void)call3(60, 1, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
        (void)call3(3, out, 0, 0);
    }
#endif
#ifdef ROOT_PROBE_LARGE_DIR
    {
        long in = call3(2, (long)"/large/zz-target", 0, 0);
        char byte = 0;
        if (in < 0 || call3(0, in, (long)&byte, 1) != 1 || byte != 'Z') {
            static const char failure[] = "SHARED_LAB FAIL large directory\n";
            (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
            (void)call3(60, 1, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
        (void)call3(3, in, 0, 0);
        long out = call3(2, (long)"/large/zz-added", 0101, 0644);
        if (out < 0 || call3(1, out, (long)"N", 1) != 1 ||
            call3(3, out, 0, 0) != 0 ||
            call3(87, (long)"/large/zz-added", 0, 0) != 0) {
            static const char failure[] = "SHARED_LAB FAIL large directory mutation\n";
            (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
            (void)call3(60, 1, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
    }
#endif
#ifdef ROOT_PROBE_SYNC
    {
        long out = call3(2, (long)"/sync-probe", 0101, 0644);
        static const char payload[] = "sync probe";
        if (out < 0 || call3(1, out, (long)payload, sizeof(payload) - 1) !=
                       (long)(sizeof(payload) - 1) ||
            call3(3, out, 0, 0) != 0 || call3(162, 0, 0, 0) != 0) {
            static const char failure[] = "SHARED_LAB FAIL sync\n";
            (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
            (void)call3(60, 1, 0, 0);
            for (;;) __asm__ volatile("pause");
        }
    }
#endif
#ifdef ROOT_PROBE_MMAP
#ifdef ROOT_PROBE_MMAP_COHERENCE
    long file = call3(2, (long)"/mmap-test", 2, 0); /* O_RDWR */
#else
    long file = call3(2, (long)"/mmap-test", 0, 0);
#endif
    if (file < 0) goto fail;
#ifdef ROOT_PROBE_MMAP_GUARD
    /* A rejected MAP_FIXED must leave the pre-existing mapping untouched. */
    long existing = call6(9, 0, 4096, 3, 0x22, -1, 0); /* anonymous private */
    if (existing < 0) goto fail;
    volatile char *sentinel = (char *)existing;
    sentinel[0] = 'Q';
    long addr = call6(9, existing, 4096, 1, 0x11, file, 0); /* FIXED|SHARED */
#elif defined(ROOT_PROBE_MMAP_PRIVATE)
    long addr = call6(9, 0, 4096, 1, 2, file, 0); /* PROT_READ, MAP_PRIVATE */
#else
    long addr = call6(9, 0, 4096, 1, 1, file, 0); /* PROT_READ, MAP_SHARED */
#endif
#ifdef ROOT_PROBE_MMAP_GUARD
    if (addr != -19 || sentinel[0] != 'Q') goto fail; /* ENODEV */
    (void)call3(11, existing, 4096, 0);
    (void)call3(3, file, 0, 0);
#else
    if (addr < 0) goto fail;
#ifdef ROOT_PROBE_MMAP_COHERENCE
    long other = call6(9, 0, 4096, 3, 1, file, 0); /* writable MAP_SHARED */
    if (other < 0) goto fail;
    volatile char *writer = (char *)other;
    volatile const char *reader = (const char *)addr;
    if (reader[0] != 'a' || writer[0] != 'a') goto fail;
    const char z = 'z';
    if (call6(18, file, (long)&z, 1, 0, 0, 0) != 1) goto fail; /* pwrite */
    if (reader[0] != 'z' || writer[0] != 'z') goto fail;
    writer[1] = 'y';
    char check = 0;
    if (call6(17, file, (long)&check, 1, 1, 0, 0) != 1 || check != 'y') goto fail;
    if (call3(26, other, 4096, 4) != 0) goto fail; /* MS_SYNC */
    (void)call3(11, other, 4096, 0);
    (void)call3(11, addr, 4096, 0);
    (void)call3(3, file, 0, 0);
    file = call3(2, (long)"/mmap-test", 0, 0);
    if (file < 0 || call6(17, file, (long)&check, 1, 1, 0, 0) != 1 || check != 'y')
        goto fail;
    (void)call3(3, file, 0, 0);
#else
    (void)call3(3, file, 0, 0); /* The VMA retains the backing file. */
    volatile const char *data = (const char *)addr;
    if (data[0] != 'a' || data[1] != 'b' || data[2] != 'c') goto fail;
#endif
#endif
#endif
    static const char message[] = "SHARED_LAB PASS\n";
#else
    static const char message[] = "SHARED_LAB FAIL live fallback\n";
#endif
    (void)call3(1, 1, (long)message, sizeof(message) - 1);
    (void)call3(60, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
#if defined(ROOT_PROBE_DISK) && defined(ROOT_PROBE_MMAP)
fail:
    {
        static const char failure[] = "SHARED_LAB FAIL disk mmap\n";
        (void)call3(1, 1, (long)failure, sizeof(failure) - 1);
        (void)call3(60, 1, 0, 0);
        for (;;) __asm__ volatile("pause");
    }
#endif
}
