/* Disposable single-process guest for high-memory allocator verification. */
#include <stddef.h>
#include <stdint.h>

enum {
    SYS_WRITE = 1,
    SYS_OPEN = 2,
    SYS_MMAP = 9,
    SYS_MUNMAP = 11,
    SYS_DUP2 = 33,
    SYS_FORK = 57,
    SYS_EXIT = 60,
    SYS_WAIT4 = 61,
    BLOCKS = 18,
    BLOCK_SIZE = 64 * 1024 * 1024,
    PAGE_SIZE = 4096,
};

static long syscall6(long number, long first, long second, long third,
                     long fourth, long fifth, long sixth)
{
    register long argument4 __asm__("r10") = fourth;
    register long argument5 __asm__("r8") = fifth;
    register long argument6 __asm__("r9") = sixth;
    long result;
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(number), "D"(first), "S"(second), "d"(third),
                       "r"(argument4), "r"(argument5), "r"(argument6)
                     : "rcx", "r11", "memory");
    return result;
}

static void report(const char *text, size_t length)
{
    (void)syscall6(SYS_WRITE, 1, (long)text, length, 0, 0, 0);
}

#define SAY(text) report(text, sizeof(text) - 1)

void _start(void)
{
    long console = syscall6(SYS_OPEN, (long)"/dev/console", 2, 0, 0, 0, 0);
    if (console >= 0)
        (void)syscall6(SYS_DUP2, console, 1, 0, 0, 0, 0);

    SAY("HIGH_MEMORY_TEST_START\n");
    unsigned char *blocks[BLOCKS] = {0};
    int mapped = 0;
    for (int block = 0; block < BLOCKS; block++) {
        /* Linux MAP_PRIVATE | MAP_ANONYMOUS, PROT_READ | PROT_WRITE. */
        long address = syscall6(SYS_MMAP, 0, BLOCK_SIZE, 3, 0x22, -1, 0);
        if ((unsigned long)address >= (unsigned long)-4095) {
            SAY("HIGH_MEMORY_TEST_MMAP_FAILED\n");
            goto cleanup;
        }
        blocks[block] = (unsigned char *)(uintptr_t)address;
        mapped++;
        for (size_t offset = 0; offset < BLOCK_SIZE; offset += PAGE_SIZE) {
            if (blocks[block][offset] != 0) {
                SAY("HIGH_MEMORY_TEST_NOT_ZERO\n");
                goto cleanup;
            }
            blocks[block][offset] = (unsigned char)(block + offset / PAGE_SIZE + 1);
        }
    }

    for (int block = 0; block < BLOCKS; block++) {
        for (size_t offset = 0; offset < BLOCK_SIZE; offset += PAGE_SIZE) {
            unsigned char expected = (unsigned char)(block + offset / PAGE_SIZE + 1);
            if (blocks[block][offset] != expected) {
                SAY("HIGH_MEMORY_TEST_CORRUPT\n");
                goto cleanup;
            }
        }
    }
#ifdef HIGH_MEMORY_TEST_FORK
    SAY("HIGH_MEMORY_TEST_FORK_START\n");
    long child = syscall6(SYS_FORK, 0, 0, 0, 0, 0, 0);
    if (child < 0) {
        SAY("HIGH_MEMORY_TEST_FORK_FAILED\n");
        goto cleanup;
    }
    if (child == 0) {
        /* Force COW for 256 MiB while the parent retains the original pages. */
        for (int block = 0; block < 4; block++) {
            for (size_t offset = 0; offset < BLOCK_SIZE; offset += PAGE_SIZE)
                blocks[block][offset] ^= 0xff;
        }
        for (int block = 0; block < 4; block++) {
            for (size_t offset = 0; offset < BLOCK_SIZE; offset += PAGE_SIZE) {
                unsigned char expected = (unsigned char)(block + offset / PAGE_SIZE + 1);
                if (blocks[block][offset] != (unsigned char)(expected ^ 0xff))
                    (void)syscall6(SYS_EXIT, 1, 0, 0, 0, 0, 0);
            }
        }
        (void)syscall6(SYS_EXIT, 0, 0, 0, 0, 0, 0);
        for (;;)
            __asm__ volatile("pause");
    }
    int status = -1;
    if (syscall6(SYS_WAIT4, child, (long)&status, 0, 0, 0, 0) != child || status != 0) {
        SAY("HIGH_MEMORY_TEST_CHILD_FAILED\n");
        goto cleanup;
    }
    for (int block = 0; block < 4; block++) {
        for (size_t offset = 0; offset < BLOCK_SIZE; offset += PAGE_SIZE) {
            unsigned char expected = (unsigned char)(block + offset / PAGE_SIZE + 1);
            if (blocks[block][offset] != expected) {
                SAY("HIGH_MEMORY_TEST_PARENT_CORRUPT\n");
                goto cleanup;
            }
        }
    }
    SAY("HIGH_MEMORY_TEST_FORK_PASS\n");
#endif
    SAY("HIGH_MEMORY_TEST_PASS\n");

cleanup:
    for (int block = 0; block < mapped; block++)
        (void)syscall6(SYS_MUNMAP, (long)blocks[block], BLOCK_SIZE, 0, 0, 0, 0);
    (void)syscall6(SYS_EXIT, 0, 0, 0, 0, 0, 0);
    for (;;)
        __asm__ volatile("pause");
}
