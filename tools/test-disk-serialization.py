#!/usr/bin/env python3
"""Verify overlapping disk operations are serialized and release the guard."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <disk.h>

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int entered, finish;
static int queued_started, second_done;

void klogprintf(const char *fmt, ...) { (void)fmt; }
static int read_blocked(int id, uint32_t lba, void *buf, uint32_t count) {
    (void)id; (void)lba; (void)buf; (void)count;
    pthread_mutex_lock(&mutex);
    entered = 1;
    pthread_cond_signal(&cond);
    while (!finish) pthread_cond_wait(&cond, &mutex);
    pthread_mutex_unlock(&mutex);
    return -7;
}
static int write_ok(int id, uint32_t lba, const void *buf, uint32_t count) {
    (void)id; (void)lba; (void)buf; (void)count;
    return 0;
}
static disk_ops_t ops = { .name = "test", .read = read_blocked, .write = write_ok };
static unsigned char storage[512];
static int read_storage(int id, uint32_t lba, void *buf, uint32_t count) {
    (void)id;
    assert(lba == 0 && count == 1);
    memcpy(buf, storage, sizeof(storage));
    return 0;
}
static int write_storage(int id, uint32_t lba, const void *buf, uint32_t count) {
    (void)id;
    assert(lba == 0 && count == 1);
    memcpy(storage, buf, sizeof(storage));
    return 0;
}
static int flush_count;
static int flush_storage(int id) {
    assert(id == 1);
    flush_count++;
    return 0;
}
static disk_ops_t ops2 = {
    .name = "test2",
    .read = read_storage,
    .write = write_storage,
    .flush = flush_storage,
};
static void *reader(void *arg) {
    (void)arg;
    assert(disk_read_sectors(0, 0, NULL, 1) == -7);
    return NULL;
}
static void *queued_reader(void *arg) {
    (void)arg;
    unsigned char scratch[512];
    __atomic_store_n(&queued_started, 1, __ATOMIC_RELEASE);
    assert(disk_read_sectors(1, 0, scratch, 1) == 0);
    __atomic_store_n(&second_done, 1, __ATOMIC_RELEASE);
    return NULL;
}
int main(void) {
    pthread_t t, queued;
    assert(disk_register(&ops) == 0);
    assert(disk_register(&ops2) == 1);
    unsigned char scratch[512], update[3] = {1, 2, 3};
    assert(pthread_create(&t, NULL, reader, NULL) == 0);
    pthread_mutex_lock(&mutex);
    while (!entered) pthread_cond_wait(&cond, &mutex);
    pthread_mutex_unlock(&mutex);
    assert(pthread_create(&queued, NULL, queued_reader, NULL) == 0);
    while (!__atomic_load_n(&queued_started, __ATOMIC_ACQUIRE)) { }
    assert(!__atomic_load_n(&second_done, __ATOMIC_ACQUIRE));
    pthread_mutex_lock(&mutex);
    finish = 1;
    pthread_cond_signal(&cond);
    pthread_mutex_unlock(&mutex);
    assert(pthread_join(t, NULL) == 0);
    assert(pthread_join(queued, NULL) == 0);
    assert(__atomic_load_n(&second_done, __ATOMIC_ACQUIRE));
    assert(disk_write_sectors(0, 0, NULL, 1) == 0);
    assert(disk_flush(0) == DISK_ERR_UNSUPPORTED);
    assert(disk_flush(1) == 0);
    assert(flush_count == 1);
    memset(storage, 0x55, sizeof(storage));
    assert(disk_update_sectors(1, 0, scratch, 1, 17, update, sizeof(update)) == 0);
    assert(storage[16] == 0x55 && storage[17] == 1 && storage[18] == 2 &&
           storage[19] == 3 && storage[20] == 0x55);
    assert(disk_update_sectors(1, 0, scratch, 1, 511, update, sizeof(update)) == -1);
    puts("PASS: disk contention and atomic read/modify/write");
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-disk-serial-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    test = tmp / "test.c"
    test.write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-pthread", "-ffunction-sections",
                    "-fdata-sections", "-I", str(root / "inc"), str(test),
                    str(root / "drv/disk/disk.c"), str(root / "core/spinlock.c"),
                    "-Wl,--gc-sections", "-o", str(tmp / "test")], check=True)
    subprocess.run([str(tmp / "test")], check=True)
