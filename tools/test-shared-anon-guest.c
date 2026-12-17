/* Freestanding AxonOS/Linux syscall fixture. Synchronization pages themselves
 * are MAP_SHARED; a broken fork path cannot accidentally satisfy these tests. */
#include <stdint.h>

static long call(long n, long a, long b, long c, long d, long e, long f)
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
#define SAY(s) ((void)call(1, 1, (long)(s), sizeof(s)-1, 0, 0, 0))
#define PAGE 4096L
#define BAD(x) ((unsigned long)(x) >= (unsigned long)-4095)
#define REQUIRE(x, msg) do { if (!(x)) { SAY("SHARED_LAB FAIL " msg "\n"); goto fail; } } while (0)
static long mmap1(long addr, long prot, long flags)
{
    return call(9, addr, PAGE, prot, flags, -1, 0);
}
static int wait_value(volatile unsigned char *p, unsigned char v)
{
    for (unsigned long i = 0; i < 1000000000UL; ++i) {
        if (*p == v) return 1;
        __asm__ volatile("pause");
    }
    return 0;
}
__attribute__((force_align_arg_pointer)) void _start(void)
{
    long fd = call(2, (long)"/dev/console", 2, 0, 0, 0, 0);
    if (fd >= 0) (void)call(33, fd, 1, 0, 0, 0, 0);
    SAY("SHARED_LAB fork fixture start\n");
    long c = mmap1(0, 3, 0x21);
    long d = mmap1(0, 3, 0x21);
    REQUIRE(!BAD(c) && !BAD(d), "initial mmap");
    volatile unsigned char *control = (void *)(uintptr_t)c;
    volatile unsigned char *data = (void *)(uintptr_t)d;
    REQUIRE(*control == 0 && *data == 0, "initial zero");
    *data = 0x35;
    long pid = call(57, 0, 0, 0, 0, 0, 0);
    REQUIRE(pid >= 0, "fork");
    if (!pid) {
        REQUIRE(*data == 0x35, "fork content");
        *data = 0x46;
        *control = 1;
        REQUIRE(wait_value(control, 2), "wait parent munmap");
        REQUIRE(*data == 0x46, "child after parent munmap");
        *data = 0x57;
        *control = 3;
        REQUIRE(call(11, d, PAGE, 0, 0, 0, 0) == 0, "child munmap");
        (void)call(60, 0, 0, 0, 0, 0, 0);
        for (;;) __asm__ volatile("pause");
    }
    REQUIRE(wait_value(control, 1), "wait child write");
    REQUIRE(*data == 0x46, "fork shared write");
    long mapped_len = PAGE;
    long moved = call(25, d, PAGE, 2 * PAGE, 1, 0, 0);
    if (!BAD(moved)) {
        d = moved;
        data = (void *)(uintptr_t)d;
        mapped_len = 2 * PAGE;
        REQUIRE(*data == 0x46, "mremap content");
    }
    REQUIRE(call(11, d, mapped_len, 0, 0, 0, 0) == 0, "parent munmap");
    *control = 2;
    REQUIRE(wait_value(control, 3), "child survives parent munmap");
    int status = -1;
    REQUIRE(call(61, pid, (long)&status, 0, 0, 0, 0) == pid && status == 0,
            "wait fork child");
    SAY("SHARED_LAB fork and munmap ok\n");
    REQUIRE(call(11, c, PAGE, 0, 0, 0, 0) == 0, "control munmap");

    c = mmap1(0, 3, 0x21);
    d = mmap1(0, 0, 0x21);
    REQUIRE(!BAD(c) && !BAD(d), "PROT_NONE mmap");
    control = (void *)(uintptr_t)c;
    data = (void *)(uintptr_t)d;
    REQUIRE(call(10, d, PAGE, 3, 0, 0, 0) == 0, "unprotect");
    REQUIRE(*data == 0, "PROT_NONE zero");
    *data = 0x68;
    REQUIRE(call(10, d, PAGE, 0, 0, 0, 0) == 0, "protect");
    pid = call(57, 0, 0, 0, 0, 0, 0);
    REQUIRE(pid >= 0, "protected fork");
    if (!pid) {
        REQUIRE(call(10, d, PAGE, 3, 0, 0, 0) == 0, "child unprotect");
        REQUIRE(*data == 0x68, "protected fork data");
        *data = 0x79;
        *control = 1;
        (void)call(60, 0, 0, 0, 0, 0, 0);
        for (;;) __asm__ volatile("pause");
    }
    REQUIRE(wait_value(control, 1), "protected child signal");
    REQUIRE(call(10, d, PAGE, 3, 0, 0, 0) == 0, "parent unprotect");
    REQUIRE(*data == 0x79, "protected shared write");
    status = -1;
    REQUIRE(call(61, pid, (long)&status, 0, 0, 0, 0) == pid && status == 0,
            "wait protected child");
    REQUIRE(call(11, d, PAGE, 0, 0, 0, 0) == 0, "protected munmap");
    REQUIRE(call(11, c, PAGE, 0, 0, 0, 0) == 0, "control final munmap");

    c = mmap1(0, 3, 0x21);
    long slot = mmap1(0, 3, 0x22);
    REQUIRE(!BAD(c) && !BAD(slot), "independent reservation");
    control = (void *)(uintptr_t)c;
    REQUIRE(call(11, slot, PAGE, 0, 0, 0, 0) == 0, "unreserve");
    pid = call(57, 0, 0, 0, 0, 0, 0);
    REQUIRE(pid >= 0, "independent fork");
    if (!pid) {
        REQUIRE(wait_value(control, 1), "independent wait parent");
        long own = mmap1(slot, 3, 0x31);
        REQUIRE(own == slot, "independent child mmap");
        volatile unsigned char *p = (void *)(uintptr_t)own;
        for (long i = 0; i < PAGE; ++i)
            REQUIRE(p[i] == 0, "independent child zero");
        p[0] = 0x82;
        *control = 2;
        REQUIRE(wait_value(control, 3), "independent wait finish");
        REQUIRE(p[0] == 0x82, "independent child data");
        REQUIRE(call(11, own, PAGE, 0, 0, 0, 0) == 0, "independent child munmap");
        (void)call(60, 0, 0, 0, 0, 0, 0);
        for (;;) __asm__ volatile("pause");
    }
    long own = mmap1(slot, 3, 0x31);
    REQUIRE(own == slot, "independent parent mmap");
    volatile unsigned char *p = (void *)(uintptr_t)own;
    for (long i = 0; i < PAGE; ++i)
        REQUIRE(p[i] == 0, "independent parent zero");
    p[0] = 0x81;
    *control = 1;
    REQUIRE(wait_value(control, 2), "independent child signal");
    REQUIRE(p[0] == 0x81, "independent parent data");
    *control = 3;
    status = -1;
    REQUIRE(call(61, pid, (long)&status, 0, 0, 0, 0) == pid && status == 0,
            "wait independent child");
    REQUIRE(call(11, own, PAGE, 0, 0, 0, 0) == 0, "independent parent munmap");
    REQUIRE(call(11, c, PAGE, 0, 0, 0, 0) == 0, "independent control munmap");
    SAY("SHARED_LAB independent processes ok\n");
    SAY("SHARED_LAB PASS\n");
    (void)call(60, 0, 0, 0, 0, 0, 0);
fail:
    (void)call(60, 1, 0, 0, 0, 0, 0);
    for (;;) __asm__ volatile("pause");
}
