/* X11 GetInputFocus round trips; freestanding so host libc is not required. */
#include <stdint.h>
#include <stddef.h>
struct timespec { long sec, nsec; };
#ifndef AXON_X11_SOCKET
#define AXON_X11_SOCKET "/tmp/.X11-unix/X0"
#endif
static long sc(long n, long a, long b, long c)
{
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return r;
}
static int transfer(int fd, void *p, size_t n, int writing)
{
    size_t off = 0;
    while (off < n) {
        long r = sc(writing ? 1 : 0, fd, (long)((char *)p + off), n - off);
        if (r <= 0) return -1;
        off += (size_t)r;
    }
    return 0;
}
static uint64_t now(void)
{
    struct timespec t;
    if (sc(228, 1, (long)&t, 0) != 0) return 0;
    return (uint64_t)t.sec * 1000000000ULL + (uint64_t)t.nsec;
}
static void number(uint64_t n)
{
    char b[24]; unsigned i = sizeof(b);
    do { b[--i] = (char)('0' + n % 10); n /= 10; } while (n);
    sc(1, 1, (long)(b + i), sizeof(b) - i);
}
#define SAY(s) ((void)sc(1, 1, (long)(s), sizeof(s)-1))
__attribute__((force_align_arg_pointer)) void _start(void)
{
    struct { uint16_t family; char path[108]; } addr = {1, AXON_X11_SOCKET};
    long fd = sc(41, 1, 1, 0);
    if (fd < 0 || sc(42, fd, (long)&addr, 2 + sizeof(AXON_X11_SOCKET)) != 0)
        goto fail;
    unsigned char setup[12] = {'l',0,11,0,0,0,0,0,0,0,0,0};
    unsigned char hdr[8], buf[256];
    if (transfer((int)fd, setup, sizeof(setup), 1) ||
        transfer((int)fd, hdr, sizeof(hdr), 0) || hdr[0] != 1) goto fail;
    size_t left = ((size_t)hdr[6] | (size_t)hdr[7] << 8) * 4;
    while (left) {
        size_t n = left < sizeof(buf) ? left : sizeof(buf);
        if (transfer((int)fd, buf, n, 0)) goto fail;
        left -= n;
    }
    uint64_t values[100], sum = 0;
    unsigned char request[4] = {43, 0, 1, 0}, reply[32];
    for (unsigned i = 0; i < 100; i++) {
        uint64_t start = now();
        if (!start || transfer((int)fd, request, 4, 1) ||
            transfer((int)fd, reply, sizeof(reply), 0) || reply[0] != 1) goto fail;
        uint64_t end = now();
        if (end < start) goto fail;
        values[i] = (end - start) / 1000;
        sum += values[i];
    }
    for (unsigned i = 1; i < 100; i++) {
        uint64_t v = values[i]; unsigned j = i;
        while (j && values[j - 1] > v) { values[j] = values[j - 1]; j--; }
        values[j] = v;
    }
    SAY("X11_LAB RTT_US samples=100 mean="); number(sum / 100);
    SAY(" p50="); number(values[49]); SAY(" p95="); number(values[94]);
    SAY(" max="); number(values[99]); SAY("\n");
    sc(60, 0, 0, 0);
fail:
    SAY("X11_LAB METRIC_FAIL x11_roundtrip\n");
    sc(60, 1, 0, 0);
    for (;;) __asm__ volatile("pause");
}
