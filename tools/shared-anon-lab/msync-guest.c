/* MAP_SHARED writeback must preserve the exact file length. */
#include <sys/stat.h>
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
__attribute__((force_align_arg_pointer)) void _start(void) {
    long console = C(2, "/dev/console", 2, 0);
    if (console >= 0) C(33, console, 1, 0);
    long fd = C(2, "/tmp/msync-test", 0102, 0644); /* O_RDWR|O_CREAT */
    if (fd < 0 || C(1, fd, "abcde", 5) != 5) goto fail;
#ifdef MSYNC_CHECK_TRUNCATE_PAGES
    if (C(77, fd, 8193, 0) != 0) goto fail;
    long wide = call6(9, 0, 12288, 3, 1, fd, 0);
    if (wide < 0) goto fail;
    volatile char *w = (char *)wide;
    if (w[8192] != 0) goto fail;
    w[4096] = 'X';
    w[8192] = 'Y';
    if (C(77, fd, 3, 0) != 0 || C(77, fd, 8193, 0) != 0)
        goto fail;
    if (w[0] != 'a' || w[2] != 'c' || w[3] != 0 ||
        w[4096] != 0 || w[8192] != 0)
        goto fail;
    SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
#endif
    long addr = call6(9, 0, 4096, 3, 1, fd, 0); /* RW, MAP_SHARED */
    if (addr < 0) goto fail;
    volatile char *p = (char *)addr;
    if (p[0] != 'a') goto fail;
#if defined(MSYNC_CHECK_RECLAIM) || defined(MSYNC_CHECK_RECLAIM_CONTROL)
    /* Exercise more than PAGECACHE_MAX distinct pages after the last mapping
     * disappears. RAMFS data must survive cache reclaim even without msync. */
    p[1] = 'Z';
    if (C(11, addr, 4096, 0) != 0) goto fail;
    long pressure = C(2, "/tmp/cache-pressure", 0102, 0644);
    /* CLOCK gives referenced entries a second chance; leave enough misses to
     * sweep the entire cache and revisit the original frame. */
#ifdef MSYNC_CHECK_RECLAIM_CONTROL
    const unsigned pages = 1024, batch = 64;
#else
    const unsigned pages = 36864, batch = 64;
#endif
    if (pressure < 0 || C(77, pressure, (long)pages * 4096, 0) != 0)
        goto fail;
    for (unsigned base = 0; base < pages; base += batch) {
        long mapping = call6(9, 0, (long)batch * 4096, 1, 1,
                             pressure, (long)base * 4096);
        if (mapping < 0) goto fail;
        volatile const char *bytes = (const char *)mapping;
        for (unsigned j = 0; j < batch; j++)
            if (bytes[j * 4096] != 0) goto fail;
        if (C(11, mapping, (long)batch * 4096, 0) != 0) goto fail;
    }
    long again = call6(9, 0, 4096, 3, 1, fd, 0);
    if (again < 0 || ((volatile char *)again)[1] != 'Z') {
        SAY("mapped data lost across cache pressure\n");
        goto fail;
    }
    SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
#endif
#ifdef MSYNC_CHECK_UNMAP_WRITE
    /* A later write must not discard unsynced changes after the last unmap. */
    p[1] = 'Z';
    if (C(11, addr, 4096, 0) != 0 ||
        call6(18, fd, (long)"Y", 1, 4, 0, 0) != 1)
        goto fail;
    {
        char data[5];
        if (call6(17, fd, (long)data, 5, 0, 0, 0) != 5 ||
            data[0] != 'a' || data[1] != 'Z' || data[4] != 'Y')
            goto fail;
    }
    SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
#endif
#ifdef MSYNC_CHECK_UNLINK
    /* An open descriptor and mapping outlive the directory entry. */
    if (C(87, "/tmp/msync-test", 0, 0) != 0) goto fail;
    {
        char before = 0;
        if (call6(17, fd, (long)&before, 1, 1, 0, 0) != 1 || before != 'b')
            goto fail;
    }
    p[1] = 'Z';
    if (C(3, fd, 0, 0) != 0 || p[1] != 'Z') goto fail;
    p[2] = 'Q';
    if (p[2] != 'Q') goto fail;
    SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
#endif
#ifdef MSYNC_CHECK_TRUNCATE
    /* A shrink followed by growth must not resurrect mapped bytes past EOF. */
    p[3] = 'X';
    if (C(77, fd, 2, 0) != 0 || C(77, fd, 5, 0) != 0) {
        SAY("truncate syscall failed\n");
        goto fail;
    }
    if (p[0] != 'a' || p[1] != 'b' || p[2] != 0 ||
        p[3] != 0 || p[4] != 0) {
        SAY("truncate mapping contains stale bytes\n");
        goto fail;
    }
    /* Stores into the partial page beyond EOF must not leak on later grow. */
    if (C(77, fd, 2, 0) != 0) goto fail;
    p[3] = 'T';
    if (C(77, fd, 5, 0) != 0 || p[3] != 0) {
        SAY("truncate growth retained an EOF-tail store\n");
        goto fail;
    }
    {
        char after[5];
        if (call6(17, fd, (long)after, 5, 0, 0, 0) != 5 ||
            after[0] != 'a' || after[1] != 'b' || after[2] != 0 ||
            after[3] != 0 || after[4] != 0) {
            SAY("truncate read contains stale bytes\n");
            goto fail;
        }
    }
    SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
#endif
#ifdef MSYNC_CHECK_TWO_MAPS
    long other = call6(9, 0, 4096, 3, 1, fd, 0);
    if (other < 0) goto fail;
    volatile char *q = (char *)other;
    if (q[0] != 'a') goto fail;
#endif
#ifdef MSYNC_CHECK_FILE_WRITE
    {
        const char y = 'Y';
        if (call6(18, fd, (long)&y, 1, 0, 0, 0) != 1 || p[0] != 'Y')
            goto fail;
        p[0] = 'a';
    }
#endif
    p[1] = 'Z';
#ifdef MSYNC_CHECK_TWO_MAPS
    if (q[1] != 'Z') goto fail;
#endif
#ifdef MSYNC_CHECK_COHERENCE
    {
        char before = 0;
        if (call6(17, fd, (long)&before, 1, 1, 0, 0) != 1 || before != 'Z')
            goto fail;
    }
#endif
    if (C(26, addr, 4096, 4) != 0) goto fail; /* MS_SYNC */
    struct stat st;
    if (C(5, fd, &st, 0) != 0 || st.st_size != 5) goto fail;
    char b[5] = {0};
    if (call6(17, fd, (long)b, 5, 0, 0, 0) != 5 ||
        b[0] != 'a' || b[1] != 'Z' || b[4] != 'e') goto fail;
    SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
fail:
    SAY("SHARED_LAB FAIL msync\n");
    C(60, 1, 0, 0);
    for (;;) __asm__ volatile("pause");
}
