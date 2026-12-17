/* Disposable QEMU fixture only. Never run this against a disk with real data. */
#include <stddef.h>
#include <stdint.h>

enum {
    SYS_READ = 0,
    SYS_WRITE = 1,
    SYS_OPEN = 2,
    SYS_SEEK = 8,
    SYS_DUP2 = 33,
    SYS_EXIT = 60,
    SYS_FSYNC = 74,
    SYS_FDATASYNC = 75,
    OPEN_READ_WRITE = 2,
    OPEN_CREATE = 0100,
};

static long syscall3(long number, long first, long second, long third)
{
    long result;
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(number), "D"(first), "S"(second), "d"(third)
                     : "rcx", "r11", "memory");
    return result;
}

static void report(const char *text, size_t length)
{
    (void)syscall3(SYS_WRITE, 1, (long)text, (long)length);
}

#define SAY(s) report(s, sizeof(s) - 1)
#define LARGE_SIZE (128u * 1024u)
static unsigned char large_data[LARGE_SIZE];

static int transfer_all(long syscall_number, long fd, unsigned char *data, size_t length)
{
    size_t done = 0;
    while (done < length) {
        long transferred = syscall3(syscall_number, fd, (long)(data + done),
                                    (long)(length - done));
        if (transferred <= 0 || (size_t)transferred > length - done)
            return -1;
        done += (size_t)transferred;
    }
    return 0;
}

void _start(void)
{
    unsigned char data[512];
    long console = syscall3(SYS_OPEN, (long)"/dev/console", OPEN_READ_WRITE, 0);
    if (console >= 0)
        (void)syscall3(SYS_DUP2, console, 1, 0);
    SAY("AXON_BLOCK_FIXTURE_START\n");

    long fd = syscall3(SYS_OPEN, (long)"/dev/nvme0n1", OPEN_READ_WRITE, 0);
    if (fd < 0)
        fd = syscall3(SYS_OPEN, (long)"/dev/sda", OPEN_READ_WRITE, 0);
    if (fd < 0) {
        SAY("AXON_BLOCK_FAIL_OPEN\n");
        goto done;
    }
    if (syscall3(SYS_READ, fd, (long)data, sizeof(data)) != sizeof(data)) {
        SAY("AXON_BLOCK_FAIL_READ\n");
        goto done;
    }
    for (size_t i = 0; i < sizeof(data); i++) {
        if (data[i] != 0x31) {
            SAY("AXON_BLOCK_FAIL_CONTENT\n");
            goto done;
        }
        data[i] = (unsigned char)(i ^ 0xa5);
    }
    if (syscall3(SYS_SEEK, fd, 512, 0) != 512 ||
        syscall3(SYS_WRITE, fd, (long)data, sizeof(data)) != sizeof(data)) {
        SAY("AXON_BLOCK_FAIL_WRITE\n");
        goto done;
    }
    if (syscall3(SYS_SEEK, fd, 512, 0) != 512 ||
        syscall3(SYS_READ, fd, (long)data, sizeof(data)) != sizeof(data)) {
        SAY("AXON_BLOCK_FAIL_REREAD\n");
        goto done;
    }
    for (size_t i = 0; i < sizeof(data); i++) {
        if (data[i] != (unsigned char)(i ^ 0xa5)) {
            SAY("AXON_BLOCK_FAIL_VERIFY\n");
            goto done;
        }
    }
    data[0] = 0x7a;
    data[1] = 0x6b;
    data[2] = 0x5c;
    if (syscall3(SYS_SEEK, fd, 2559, 0) != 2559 ||
        syscall3(SYS_WRITE, fd, (long)data, 3) != 3) {
        SAY("AXON_BLOCK_FAIL_UNALIGNED_WRITE\n");
        goto done;
    }
    if (syscall3(SYS_SEEK, fd, 2558, 0) != 2558 ||
        syscall3(SYS_READ, fd, (long)data, 5) != 5 ||
        data[0] != 0 || data[1] != 0x7a || data[2] != 0x6b ||
        data[3] != 0x5c || data[4] != 0) {
        SAY("AXON_BLOCK_FAIL_UNALIGNED_READ\n");
        goto done;
    }
    for (size_t i = 0; i < LARGE_SIZE; i++)
        large_data[i] = (unsigned char)((i * 73u + 19u) ^ (i >> 8));
    if (syscall3(SYS_SEEK, fd, 4096, 0) != 4096 ||
        transfer_all(SYS_WRITE, fd, large_data, LARGE_SIZE) != 0) {
        SAY("AXON_BLOCK_FAIL_LARGE_WRITE\n");
        goto done;
    }
    for (size_t i = 0; i < LARGE_SIZE; i++)
        large_data[i] = 0;
    if (syscall3(SYS_SEEK, fd, 4096, 0) != 4096 ||
        transfer_all(SYS_READ, fd, large_data, LARGE_SIZE) != 0) {
        SAY("AXON_BLOCK_FAIL_LARGE_READ\n");
        goto done;
    }
    for (size_t i = 0; i < LARGE_SIZE; i++) {
        if (large_data[i] != (unsigned char)((i * 73u + 19u) ^ (i >> 8))) {
            SAY("AXON_BLOCK_FAIL_LARGE_CONTENT\n");
            goto done;
        }
    }
    if (syscall3(SYS_FSYNC, fd, 0, 0) != 0 ||
        syscall3(SYS_FDATASYNC, fd, 0, 0) != 0) {
        SAY("AXON_BLOCK_FAIL_FSYNC\n");
        goto done;
    }
    long file = syscall3(SYS_OPEN, (long)"/fsync-probe",
                         OPEN_READ_WRITE | OPEN_CREATE, 0600);
    if (file < 0 || syscall3(SYS_FSYNC, file, 0, 0) != 0 ||
        syscall3(SYS_FDATASYNC, file, 0, 0) != 0) {
        SAY("AXON_BLOCK_FAIL_FILE_FSYNC\n");
        goto done;
    }
    SAY("AXON_BLOCK_PASS\n");
done:
    (void)syscall3(SYS_EXIT, 0, 0, 0);
    for (;;)
        __asm__ volatile("pause");
}
