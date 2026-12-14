/* Freestanding private-initfs probe. Not a normal desktop init or FPS test. */
#include <stdint.h>
#include <stddef.h>
static long call6(long nr, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result)
                     : "a"(nr), "D"(a), "S"(b), "d"(c),
                       "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return result;
}
static long console;
static void say(const char *s)
{
    long n = 0;
    while (s[n]) n++;
    call6(1, console, (long)s, n, 0, 0, 0);
}
static void number(uint64_t n)
{
    char text[32]; unsigned i = sizeof(text) - 1;
    text[i] = 0;
    do { text[--i] = '0' + n % 10; n /= 10; } while (n);
    say(text + i);
}
static void dump(const char *path)
{
    long fd = call6(257, -100, (long)path, 0, 0, 0, 0);
    char text[2048];
    long n = fd < 0 ? -1 : call6(0, fd, (long)text, sizeof(text), 0, 0, 0);
    say(path); say(":\n");
    if (n > 0) call6(1, console, (long)text, n, 0, 0, 0);
    else say("unavailable\n");
    if (fd >= 0) call6(3, fd, 0, 0, 0, 0, 0);
}
static uint64_t now_ms(void)
{
    struct { int64_t sec, nsec; } ts;
    if (call6(228, 1, (long)&ts, 0, 0, 0, 0) < 0) return 0;
    return (uint64_t)ts.sec * 1000 + (uint64_t)ts.nsec / 1000000;
}
void _start(void)
{
    console = call6(257, -100, (long)"/dev/console", 2, 0, 0, 0);
    if (console < 0) goto done;
    dump("/sys/kernel/ram_mb");
    dump("/proc/meminfo");
    const unsigned long length = 144UL << 20;
    long fd = call6(257, -100, (long)"/tmp/pagecache-probe", 0x242, 0600, 0, 0);
    if (fd < 0 || call6(77, fd, length, 0, 0, 0, 0) != 0) {
        say("FAIL: pagecache fixture create/truncate\n"); goto done;
    }
    say("PAGECACHE_PROBE: starting 144MiB shared mapping\n");
    uint64_t start = now_ms();
    long mapping = call6(9, 0, length, 3, 1, fd, 0);
    if (mapping < 0) { say("FAIL: shared mmap errno="); number(-mapping); say("\n"); goto done; }
    volatile unsigned char *p = (volatile unsigned char *)mapping;
    for (unsigned long i = 0; i < length; i += 4096) {
        if (p[i] != 0) { say("FAIL: shared mmap initial content\n"); goto done; }
        p[i] = (unsigned char)(i / 4096 + 1);
    }
    say("PAGECACHE_PROBE: fill_ms="); number(now_ms() - start); say("\n");
    long alias = call6(9, 0, 4096, 3, 1, fd, 0);
    if (alias < 0 || *(volatile unsigned char *)alias != 1) {
        say("FAIL: MAP_SHARED alias coherence\n"); goto done;
    }
    *(volatile unsigned char *)alias = 123;
    if (p[0] != 123) { say("FAIL: shared alias writes\n"); goto done; }
    if (call6(11, alias, 4096, 0, 0, 0, 0) != 0 ||
        call6(11, mapping, length, 0, 0, 0, 0) != 0) {
        say("FAIL: shared munmap\n"); goto done;
    }
    call6(3, fd, 0, 0, 0, 0, 0);
    dump("/proc/meminfo");
    say("PASS: pagecache over target, zero fill, shared aliases and munmap\n");
done:
    call6(60, 0, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
