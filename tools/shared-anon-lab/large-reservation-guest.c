/* SpiderMonkey ESR 153 reserves this much VA before committing code pages.
 * The reservation must work even when its size exceeds available guest RAM. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    const size_t length = (size_t)2044 << 20;
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        return 1;
    char *base = mmap((void *)0x1a0000000000ULL, length, PROT_NONE,
                      flags | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) {
        perror("reserve 2044 MiB");
        return 1;
    }

    /* Commit one page at each end. The middle stays untouched. */
    char *last = base + length - page;
    if (mmap(base, page, PROT_READ | PROT_WRITE, flags | MAP_FIXED, -1, 0) != base ||
        mmap(last, page, PROT_READ | PROT_WRITE, flags | MAP_FIXED, -1, 0) != last) {
        perror("commit reserved page");
        return 1;
    }
    base[0] = 17;
    last[0] = 29;
    /* x86-64: mov eax, 42; ret. Install while RW, execute only after RX. */
    const unsigned char code[] = {0xb8, 42, 0, 0, 0, 0xc3};
    memcpy(last + 16, code, sizeof(code));
    if (mprotect(last, page, PROT_READ | PROT_EXEC)) {
        perror("protect committed page");
        return 1;
    }
    if (base[0] != 17 || last[0] != 29 || ((int (*)(void))(last + 16))() != 42) {
        fputs("committed pages did not retain independent contents\n", stderr);
        return 1;
    }
    int pipefd[2];
    if (pipe(pipefd) || write(pipefd[1], last, 1) != 1 ||
        read(pipefd[0], base + 1, 1) != 1 || base[1] != 29) {
        perror("pipe through reserved pages");
        return 1;
    }
    close(pipefd[0]);
    close(pipefd[1]);
    if (mprotect(last, page, PROT_NONE))
        return 1;
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (!pid) {
        if (mprotect(last, page, PROT_READ | PROT_WRITE) ||
            base[0] != 17 || last[0] != 29)
            _exit(2);
        volatile char *child_first = base;
        volatile char *child_last = last;
        *child_first = 81;
        *child_last = 82;
        _exit(*child_first == 81 && *child_last == 82 ? 0 : 3);
    }
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0 || mprotect(last, page, PROT_READ) ||
        base[0] != 17 || last[0] != 29) {
        fputs("private pages did not survive fork independently\n", stderr);
        return 1;
    }
    if (munmap(base, length)) {
        perror("unmap reservation");
        return 1;
    }
    if (mprotect(last, page, PROT_READ) != -1 || errno != ENOMEM) {
        fputs("released page still mapped\n", stderr);
        return 1;
    }
    puts("PASS: large sparse reservation, RW/RX, pipe, fork and release");
    return 0;
}
