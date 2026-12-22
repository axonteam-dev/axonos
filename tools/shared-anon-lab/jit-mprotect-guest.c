/* Exercise the anonymous RW -> RX -> RW -> RX sequence used by JITs. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int emit(void *p, uint32_t value)
{
    unsigned char code[] = {0xb8, 0, 0, 0, 0, 0xc3}; /* mov eax,imm32; ret */
    memcpy(code + 1, &value, sizeof(value));
    memcpy(p, code, sizeof(code));
    __builtin___clear_cache(p, (char *)p + sizeof(code));
    return 0;
}

int main(void)
{
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return 1;
    void *p = mmap(NULL, (size_t)page * 3, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); return 1; }
    void *code = (char *)p + page;
    if (mprotect(code, (size_t)page, PROT_READ | PROT_WRITE)) {
        perror("mprotect RW"); return 1;
    }
    emit(code, 42);
    if (mprotect(code, (size_t)page, PROT_READ | PROT_EXEC)) {
        perror("mprotect RX"); return 1;
    }
    int (*fn)(void) = (int (*)(void))code;
    if (fn() != 42) { fprintf(stderr, "FAIL first JIT code\n"); return 1; }
    if (mprotect(code, (size_t)page, PROT_READ | PROT_WRITE)) {
        perror("mprotect RW again"); return 1;
    }
    emit(code, 73);
    if (mprotect(code, (size_t)page, PROT_READ | PROT_EXEC)) {
        perror("mprotect RX again"); return 1;
    }
    if (fn() != 73) { fprintf(stderr, "FAIL rewritten JIT code\n"); return 1; }
    if (munmap(p, (size_t)page * 3)) { perror("munmap"); return 1; }
    puts("PASS: JIT code survives mprotect transitions");
    return 0;
}
