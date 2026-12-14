#!/usr/bin/env python3
"""Exercise the kernel spinlock with contending host threads."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
typedef struct { volatile uint32_t lock; } spinlock_t;
void acquire(spinlock_t *);
void release(spinlock_t *);
int try_acquire(spinlock_t *);
static spinlock_t lock;
static unsigned long count;
enum { THREADS = 8, ITERATIONS = 25000 };
static void *run(void *unused) {
    (void)unused;
    for (int i = 0; i < ITERATIONS; i++) {
        acquire(&lock);
        count++;
        release(&lock);
    }
    return NULL;
}
int main(void) {
    pthread_t threads[THREADS];
    assert(try_acquire(&lock));
    assert(!try_acquire(&lock));
    release(&lock);
    for (int i = 0; i < THREADS; i++)
        assert(!pthread_create(&threads[i], NULL, run, NULL));
    for (int i = 0; i < THREADS; i++)
        assert(!pthread_join(threads[i], NULL));
    assert(count == THREADS * ITERATIONS);
    puts("PASS: spinlock contention and try_acquire");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-spinlock-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    (tmp / "test.c").write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "inc"), "-c", str(root / "core/spinlock.c"),
                    "-o", str(tmp / "spinlock.o")], check=True)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-pthread", str(tmp / "test.c"), str(tmp / "spinlock.o"),
                    "-o", str(tmp / "test")], check=True)
    subprocess.run([str(tmp / "test")], check=True)
