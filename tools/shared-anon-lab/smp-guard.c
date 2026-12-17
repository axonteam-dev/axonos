/* Verify that shared-anonymous mappings fail closed with multiple vCPUs. */
#include <stdint.h>

#ifndef EXPECTED_CPUS
#define EXPECTED_CPUS 2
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

__attribute__((force_align_arg_pointer)) void _start(void)
{
    long fd = call6(2, (long)"/dev/console", 2, 0, 0, 0, 0);
    if (fd >= 0)
        (void)call6(33, fd, 1, 0, 0, 0, 0);
    SAY("SHARED_LAB SMP guard start\n");
    /* sched_getaffinity reports online CPUs in the experimental SMP build.
     * Wait for the AP handshake, rather than treating topology as online. */
    uint64_t mask = 0;
    const uint64_t expected = (1ULL << EXPECTED_CPUS) - 1;
    for (unsigned i = 0; i < 100000 && (mask & expected) != expected; i++) {
        if (call6(204, 0, sizeof(mask), (long)&mask, 0, 0, 0) < 0)
            break;
        if ((mask & expected) != expected)
            (void)call6(24, 0, 0, 0, 0, 0, 0);
    }
    if ((mask & expected) != expected) {
        SAY("SHARED_LAB FAIL expected CPUs not online\n");
        (void)call6(60, 1, 0, 0, 0, 0, 0);
        for (;;)
            __asm__ volatile("pause");
    }
    SAY("SHARED_LAB expected CPUs online\n");
    long result = call6(9, 0, 4096, 3, 0x21, -1, 0);
    if (result != -12) {
        SAY("SHARED_LAB FAIL expected ENOMEM on SMP\n");
        (void)call6(60, 1, 0, 0, 0, 0, 0);
    }
    SAY("SHARED_LAB PASS\n");
    (void)call6(60, 0, 0, 0, 0, 0, 0);
    for (;;)
        __asm__ volatile("pause");
}
