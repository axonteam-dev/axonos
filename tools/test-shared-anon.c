#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static void die(const char *what)
{
    dprintf(2, "FAIL: %s: %s\n", what, strerror(errno));
    _exit(1);
}

static void check(int ok, const char *what)
{
    if (!ok) {
        dprintf(2, "FAIL: %s\n", what);
        _exit(1);
    }
}

static void send_byte(int fd)
{
    char c = 'x';
    if (write(fd, &c, 1) != 1)
        die("write");
}

static void receive_byte(int fd)
{
    char c;
    if (read(fd, &c, 1) != 1)
        die("read");
}

static void wait_ok(pid_t pid)
{
    int status;
    if (waitpid(pid, &status, 0) != pid)
        die("waitpid");
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child failed");
}

int main(void)
{
    dprintf(1, "SHARED_ANON: started\n");
    long p = sysconf(_SC_PAGESIZE);
    int down[2], up[2];
    check(p > 0, "page size");
    size_t page = (size_t)p;
    void *slot = mmap(NULL, page, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (slot == MAP_FAILED)
        die("reserve slot");
    if (munmap(slot, page))
        die("release slot");
    if (pipe(down) || pipe(up))
        die("pipe");

    /* These mappings are created independently *after* fork at the same VA. */
    pid_t pid = fork();
    if (pid < 0)
        die("fork independent");
    if (pid == 0) {
        dprintf(1, "SHARED_ANON: independent child\n");
        close(down[1]);
        close(up[0]);
        receive_byte(down[0]);
        dprintf(1, "SHARED_ANON: child received start\n");
        unsigned char *q = mmap(slot, page, PROT_READ | PROT_WRITE,
                                MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (q == MAP_FAILED)
            die("child mmap");
        dprintf(1, "SHARED_ANON: child mapped\n");
        for (size_t i = 0; i < page; i++)
            check(q[i] == 0, "independent mapping is not zero");
        q[0] = 0x22;
        send_byte(up[1]);
        receive_byte(down[0]);
        check(q[0] == 0x22, "independent mapping was modified");
        if (munmap(q, page))
            die("child munmap");
        _exit(0);
    }
    close(down[0]);
    close(up[1]);
    dprintf(1, "SHARED_ANON: independent parent\n");
    unsigned char *q = mmap(slot, page, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (q == MAP_FAILED)
        die("parent mmap");
    dprintf(1, "SHARED_ANON: parent mapped\n");
    for (size_t i = 0; i < page; i++)
        check(q[i] == 0, "parent mapping is not zero");
    dprintf(1, "SHARED_ANON: parent zero verified\n");
    q[0] = 0x11;
    dprintf(1, "SHARED_ANON: parent stored\n");
    send_byte(down[1]);
    dprintf(1, "SHARED_ANON: parent sent start\n");
    receive_byte(up[0]);
    check(q[0] == 0x11, "independent processes share a mapping");
    send_byte(down[1]);
    wait_ok(pid);
    if (munmap(q, page))
        die("parent munmap");
    close(down[1]);
    close(up[0]);
    dprintf(1, "SHARED_ANON: independent complete\n");

    /* A new mapping must not inherit stale bytes or overwrite a neighbour,
     * even when both addresses lie in the same 2 MiB page-table region. */
    q = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (q == MAP_FAILED)
        die("reserve neighbours");
    if (munmap(q, 2 * page))
        die("release neighbours");
    unsigned char *a = mmap(q, page, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (a == MAP_FAILED)
        die("first neighbour mmap");
    a[0] = 0x7a;
    unsigned char *b = mmap(q + page, page, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (b == MAP_FAILED)
        die("second neighbour mmap");
    check(a[0] == 0x7a && b[0] == 0, "adjacent mappings interfered");
    b[0] = 0x7b;
    if (munmap(b, page))
        die("second neighbour munmap");
    b = mmap(q + page, page, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (b == MAP_FAILED)
        die("second neighbour remap");
    check(a[0] == 0x7a && b[0] == 0, "remap retained data or damaged neighbour");
    if (munmap(q, 2 * page))
        die("neighbours munmap");

    dprintf(1, "SHARED_ANON: neighbours complete\n");
    q = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (q == MAP_FAILED)
        die("shared mmap");
    for (size_t i = 0; i < 3 * page; i++)
        check(q[i] == 0, "new shared mapping is not zero");
    q[0] = 0x31;
    q[page] = 0x32;
    q[2 * page] = 0x33;
    if (pipe(down) || pipe(up))
        die("pipe");
    pid = fork();
    if (pid < 0)
        die("fork shared");
    if (pid == 0) {
        close(down[1]);
        close(up[0]);
        check(q[0] == 0x31 && q[page] == 0x32 && q[2 * page] == 0x33,
              "fork lost initialized shared pages");
        q[page] = 0x42;
        send_byte(up[1]);
        receive_byte(down[0]);
        check(q[0] == 0x51 && q[page] == 0x42 && q[2 * page] == 0x33,
              "shared pages lost after parent munmap");
        q[2 * page] = 0x53;
        if (munmap(q, 3 * page))
            die("child final munmap");
        _exit(0);
    }
    close(down[0]);
    close(up[1]);
    receive_byte(up[0]);
    check(q[page] == 0x42, "child write not shared");
    q[0] = 0x51;
    if (munmap(q, 3 * page))
        die("parent final munmap");
    send_byte(down[1]);
    wait_ok(pid);
    close(down[1]);
    close(up[0]);
    dprintf(1, "SHARED_ANON: fork complete\n");

    q = mmap(NULL, page, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (q == MAP_FAILED)
        die("protected mmap");
    q[0] = 0x61;
    if (mprotect(q, page, PROT_NONE))
        die("protect none");
    if (pipe(down) || pipe(up))
        die("pipe");
    pid = fork();
    if (pid < 0)
        die("fork protected");
    if (pid == 0) {
        close(down[1]);
        close(up[0]);
        if (mprotect(q, page, PROT_READ | PROT_WRITE))
            die("child unprotect");
        check(q[0] == 0x61, "protected page lost across fork");
        q[0] = 0x62;
        send_byte(up[1]);
        receive_byte(down[0]);
        if (munmap(q, page))
            die("child protected munmap");
        _exit(0);
    }
    close(down[0]);
    close(up[1]);
    receive_byte(up[0]);
    if (mprotect(q, page, PROT_READ | PROT_WRITE))
        die("parent unprotect");
    check(q[0] == 0x62, "protected page stopped sharing");
    send_byte(down[1]);
    wait_ok(pid);
    check(q[0] == 0x62, "child munmap damaged parent page");
    if (munmap(q, page))
        die("protected final munmap");
    close(down[1]);
    close(up[0]);
    dprintf(1, "SHARED_ANON: protection complete\n");

    q = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (q == MAP_FAILED)
        die("reserve mremap");
    if (munmap(q, page))
        die("release mremap page");
    a = mmap(q, page, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (a == MAP_FAILED)
        die("mremap shared mmap");
    a[0] = 0x71;
    if (pipe(down) || pipe(up))
        die("pipe");
    pid = fork();
    if (pid < 0)
        die("fork mremap");
    if (pid == 0) {
        close(down[1]);
        close(up[0]);
        receive_byte(down[0]);
        check(a[0] == 0x71, "mremap damaged child mapping");
        a[0] = 0x72;
        send_byte(up[1]);
        _exit(0);
    }
    close(down[0]);
    close(up[1]);
    unsigned char *moved = mremap(a, page, 2 * page, MREMAP_MAYMOVE);
    if (moved == MAP_FAILED)
        moved = a; /* Fail-closed implementations may reject shared mremap. */
    send_byte(down[1]);
    receive_byte(up[0]);
    check(moved[0] == 0x72, "mremap broke shared backing");
    wait_ok(pid);
    if (munmap(moved, moved == a ? page : 2 * page) ||
        munmap(q + page, 2 * page))
        die("mremap final munmap");
    close(down[1]);
    close(up[0]);
    puts("PASS: shared anonymous zero, independent mappings, fork and munmap");
    return 0;
}
