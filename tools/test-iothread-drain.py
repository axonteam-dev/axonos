#!/usr/bin/env python3
"""Verify draining waits for an operation already removed from the queue."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <disk.h>
#include <iothread.h>
#include <spinlock.h>
#include <thread.h>
extern void *malloc(size_t);
extern void free(void *);

static pthread_mutex_t io_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int entered, finish;
static pthread_t worker;
static void (*worker_fn)(void);
static thread_t fake_thread;

void *kmalloc(size_t size) { return malloc(size); }
void kfree(void *p) { free(p); }
void klogprintf(const char *fmt, ...) { (void)fmt; }
void acquire_irqsave(spinlock_t *l, unsigned long *f) {
    (void)l; *f = 0; assert(!pthread_mutex_lock(&io_mutex));
}
void release_irqrestore(spinlock_t *l, unsigned long f) {
    (void)l; (void)f; assert(!pthread_mutex_unlock(&io_mutex));
}
void thread_yield(void) { sched_yield(); }
thread_t *thread_current(void) { return &fake_thread; }
static void *run(void *arg) { (void)arg; worker_fn(); return NULL; }
thread_t *thread_create(void (*fn)(void), const char *name) {
    (void)name; worker_fn = fn;
    assert(!pthread_create(&worker, NULL, run, NULL)); return &fake_thread;
}
int disk_count(void) { return 1; }
int disk_read_sectors(int id, uint32_t lba, void *buf, uint32_t sectors) {
    (void)id; (void)lba; (void)buf; (void)sectors;
    assert(!pthread_mutex_lock(&gate));
    entered = 1; assert(!pthread_cond_broadcast(&cv));
    while (!finish) assert(!pthread_cond_wait(&cv, &gate));
    assert(!pthread_mutex_unlock(&gate));
    return 0;
}
int disk_write_sectors(int id, uint32_t lba, const void *buf, uint32_t sectors) {
    (void)id; (void)lba; (void)buf; (void)sectors; return 0;
}
int main(void) {
    uint8_t buf[512];
    iothread_init();
    int id = iothread_schedule_request(IO_OP_READ, 0, 0, buf, sizeof(buf));
    assert(id > 0);
    assert(!pthread_mutex_lock(&gate));
    while (!entered) assert(!pthread_cond_wait(&cv, &gate));
    assert(iothread_pending()); /* Queue empty, but disk read still active. */
    finish = 1; assert(!pthread_cond_signal(&cv));
    assert(!pthread_mutex_unlock(&gate));
    iothread_drain();
    assert(!iothread_pending());
    assert(iothread_wait_completion(id) == 0);
    puts("PASS: I/O drain includes in-flight requests");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-io-drain-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    test = tmp / "test.c"
    test.write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-pthread", "-ffunction-sections",
                    "-fdata-sections", "-I", str(root / "inc"), str(test),
                    str(root / "cpu/thread/iothread.c"), "-Wl,--gc-sections",
                    "-o", str(tmp / "test")], check=True)
    subprocess.run([str(tmp / "test")], check=True, timeout=15)
