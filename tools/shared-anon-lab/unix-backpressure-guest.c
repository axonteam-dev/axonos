/* A reader must drain a stream while a writer exceeds its queue capacity. */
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
    int pair[2];
#ifdef UNIX_LISTENER_TEST
    struct { unsigned short family; char path[108]; } addr = {1, "/tmp/journal-stream-test"};
    long listener = C(41, 1, 1, 0);
    if (listener < 0 ||
        C(49, listener, &addr, 2 + sizeof("/tmp/journal-stream-test")) != 0 ||
        C(50, listener, 8, 0) != 0) goto fail;
#else
    if (call6(53, 1, 1, 0, (long)pair, 0, 0) != 0) goto fail;
#endif
    long child = C(57, 0, 0, 0);
    if (child < 0) goto fail;
    if (child == 0) {
#ifdef UNIX_LISTENER_TEST
        C(3, listener, 0, 0);
        pair[1] = (int)C(41, 1, 1, 0);
        if (pair[1] < 0 ||
            C(42, pair[1], &addr, 2 + sizeof("/tmp/journal-stream-test")) != 0)
            C(60, 3, 0, 0);
#else
        C(3, pair[0], 0, 0);
#endif
        char data[1024];
        for (unsigned i = 0; i < sizeof(data); i++) data[i] = 'x';
        for (unsigned i = 0; i < 128; i++) {
            long n = C(1, pair[1], data, sizeof(data));
            if (n != (long)sizeof(data)) C(60, 2, 0, 0);
        }
        C(3, pair[1], 0, 0);
        C(60, 0, 0, 0);
        for (;;) __asm__ volatile("pause");
    }
#ifdef UNIX_LISTENER_TEST
    pair[0] = (int)C(43, listener, 0, 0);
    if (pair[0] < 0) goto fail;
    C(3, listener, 0, 0);
#else
    C(3, pair[1], 0, 0);
#endif
#ifdef UNIX_EPOLL_TEST
    /* journald drains sockets through edge-triggered readiness. */
    if (C(72, pair[0], 4, 04000) != 0) goto fail; /* F_SETFL, O_NONBLOCK */
    long epoll = C(291, 0, 0, 0);
    struct __attribute__((packed)) { unsigned events; unsigned long data; } event;
    event.events = 0x80000001u; /* EPOLLET|EPOLLIN */
    event.data = 0x1234;
    if (epoll < 0 || call6(233, epoll, 1, pair[0], (long)&event, 0, 0) != 0)
        goto fail;
#endif
    unsigned received = 0;
    char data[513];
    while (received < 128u * 1024u) {
#ifdef UNIX_EPOLL_TEST
        struct __attribute__((packed)) { unsigned events; unsigned long data; } ready;
        if (call6(232, epoll, (long)&ready, 1, 5000, 0, 0) != 1 ||
            ready.data != 0x1234) goto fail;
        for (;;) {
#endif
        long n = C(0, pair[0], data, sizeof(data));
#ifdef UNIX_EPOLL_TEST
        if (n == -11) break; /* EAGAIN: wait for the next edge */
        if (n == 0 && received == 128u * 1024u) break;
#endif
        if (n <= 0) goto fail;
        for (long i = 0; i < n; i++) if (data[i] != 'x') goto fail;
        received += (unsigned)n;
#ifdef UNIX_EPOLL_TEST
        if (received == 128u * 1024u) break;
        }
#endif
    }
    int status = -1;
    if (call6(61, child, (long)&status, 0, 0, 0, 0) != child || status != 0)
        goto fail;
    SAY("SHARED_LAB PASS\n");
    C(60, 0, 0, 0);
fail:
    SAY("SHARED_LAB FAIL unix stream backpressure\n");
    C(60, 1, 0, 0);
    for (;;) __asm__ volatile("pause");
}
