/* A user-provided pthread stack is a virtual range, not a physical address.
 * glibc places both the pthread descriptor and its clear_child_tid word here. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void *worker(void *arg)
{
    volatile char local;
    uintptr_t base = (uintptr_t)arg;
    uintptr_t sp = (uintptr_t)&local;
    errno = EDOM;
    return sp >= base && sp - base < (2UL << 20) ? arg : NULL;
}

int main(void)
{
    const size_t size = 2UL << 20;
    size_t guard = sysconf(_SC_PAGESIZE);
    char *mapping = mmap((void *)(1ULL << 39), size + guard, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED || (uintptr_t)mapping <= UINT32_MAX ||
        mprotect(mapping + guard, size, PROT_READ | PROT_WRITE)) {
        perror("high stack mapping");
        return 1;
    }
    pthread_attr_t attr;
    pthread_t thread;
    void *result = NULL;
    int rc = pthread_attr_init(&attr);
    if (!rc) rc = pthread_attr_setstack(&attr, mapping + guard, size);
    errno = ERANGE;
    if (!rc) rc = pthread_create(&thread, &attr, worker, mapping + guard);
    if (!rc) rc = pthread_join(thread, &result);
    if (rc || result != mapping + guard || errno != ERANGE) {
        printf("FAIL: high pthread stack: rc=%d (%s), result=%p errno=%d\n",
               rc, strerror(rc), result, errno);
        return 1;
    }
    pthread_attr_destroy(&attr);
    if (munmap(mapping, size + guard))
        return 1;
    puts("PASS: pthread starts and joins on a high stack with separate TLS");
    return 0;
}
