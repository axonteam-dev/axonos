/* Disposable smoke test: independent processes, not shared address spaces. */
#include <stdint.h>

#ifndef WAIT_ANY
#define WAIT_ANY 0
#endif
#ifndef TEST_AFFINITY
#define TEST_AFFINITY 0
#endif

static long call6(long n, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b),
                     "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return result;
}

#define SAY(s) ((void)call6(1, 1, (long)(s), sizeof(s) - 1, 0, 0, 0))

static void finish(int code)
{
    (void)call6(60, code, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}

__attribute__((force_align_arg_pointer)) void _start(void)
{
    long fd = call6(2, (long)"/dev/console", 2, 0, 0, 0, 0);
    if (fd >= 0)
        (void)call6(33, fd, 1, 0, 0, 0, 0);
    SAY("SHARED_LAB process stress start\n");
    uint64_t online = 0;
    for (unsigned i = 0; i < 100000 && (online & 15) != 15; ++i) {
        if (call6(204, 0, sizeof(online), (long)&online, 0, 0, 0) < 0)
            break;
        if ((online & 15) != 15)
            (void)call6(24, 0, 0, 0, 0, 0, 0);
    }
    if ((online & 15) != 15) {
        SAY("SHARED_LAB FAIL four CPUs not online\n");
        finish(1);
    }
    SAY("SHARED_LAB all CPUs online\n");
    long children[4];
    for (unsigned i = 0; i < 4; ++i) {
        long pid = call6(57, 0, 0, 0, 0, 0, 0);
        if (pid < 0) {
            SAY("SHARED_LAB FAIL fork\n");
            finish(1);
        }
        if (pid == 0) {
            SAY("SHARED_LAB child started\n");
            unsigned required = 1u << i;
            if (TEST_AFFINITY) {
                uint64_t mask = required;
                if (call6(203, 0, sizeof(mask), (long)&mask, 0, 0, 0) != 0)
                    finish(255);
                mask = 0;
                if (call6(204, 0, sizeof(mask), (long)&mask, 0, 0, 0) != sizeof(mask) ||
                    mask != required)
                    finish(255);
            }
            unsigned seen = 0;
            for (unsigned j = 0; j < 1000; ++j) {
                uint32_t cpu = 99;
                if (call6(309, (long)&cpu, 0, 0, 0, 0, 0) != 0 || cpu >= 4)
                    finish(255);
                seen |= 1u << cpu;
                if (TEST_AFFINITY && seen != required)
                    finish(255);
                if (call6(39, 0, 0, 0, 0, 0, 0) <= 0)
                    finish(255);
                (void)call6(24, 0, 0, 0, 0, 0, 0);
            }
            SAY("SHARED_LAB child completed\n");
            finish((int)seen);
        }
        children[i] = pid;
        SAY("SHARED_LAB fork returned\n");
    }
    SAY("SHARED_LAB waiting for children\n");
    unsigned seen = 0;
    unsigned reaped = 0;
    for (unsigned i = 0; i < 4; ++i) {
        int status = 0;
        long got = call6(61, WAIT_ANY ? -1 : children[i], (long)&status, 0, 0, 0, 0);
        unsigned matched = 4;
        for (unsigned j = 0; j < 4; ++j)
            if (children[j] == got)
                matched = j;
        if (matched == 4 || (reaped & (1u << matched)) ||
            (!WAIT_ANY && got != children[i]) || (status & 0x7f) ||
            ((status >> 8) & 255) == 255) {
            SAY("SHARED_LAB FAIL child status\n");
            finish(1);
        }
        reaped |= 1u << matched;
        seen |= (unsigned)(status >> 8) & 255;
        SAY("SHARED_LAB child reaped\n");
    }
    if (!(seen & ~1u)) {
        SAY("SHARED_LAB FAIL no child observed on an AP\n");
        finish(1);
    }
    SAY("SHARED_LAB PASS\n");
    finish(0);
}
