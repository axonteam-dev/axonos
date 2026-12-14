#!/usr/bin/env python3
"""Test actual eventfd wait transitions with a deterministic scheduler stub."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "syscall/dispatch/syscall_dispatch.c").read_text()


def function(name):
    start = source.index(f"static ssize_t {name}(")
    return source[start:source.index("\n}\n", start) + 3]


program = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
typedef struct { uint64_t tid; } thread_t;
typedef struct {
    uint64_t count;
    int nonblock, semaphore, reader_waiter_tid, writer_waiter_tid;
    int lock;
} eventfd_t;
static eventfd_t *current_event;
static int is_blocked, yields;
static void acquire_irqsave(int *lock, unsigned long *flags) {
    assert(!*lock); *lock = 1; *flags = 0;
}
static void release_irqrestore(int *lock, unsigned long flags) {
    (void)flags; assert(*lock); *lock = 0;
}
static void thread_block(int tid) {
    assert(tid == 42);
    /* A producer cannot publish a wake before blocking is established. */
    assert(current_event->lock);
    is_blocked = 1;
}
static void thread_unblock(int tid) {
    assert(tid == 42);
    is_blocked = 0;
}
static void thread_yield(void) {
    assert(is_blocked && !current_event->lock);
    yields++;
    if (current_event->reader_waiter_tid == 42) {
        current_event->count = 1;
        current_event->reader_waiter_tid = -1;
    } else {
        assert(current_event->writer_waiter_tid == 42);
        current_event->count = 0;
        current_event->writer_waiter_tid = -1;
    }
    thread_unblock(42);
}
''' + function("eventfd_read_bytes") + function("eventfd_write_bytes") + r'''
int main(void) {
    eventfd_t e = {.reader_waiter_tid = -1, .writer_waiter_tid = -1};
    thread_t task = {.tid = 42};
    uint64_t value;
    current_event = &e;
    assert(eventfd_read_bytes(&e, &value, 8, &task) == 8);
    assert(value == 1 && yields == 1);
    e.count = UINT64_MAX - 1; value = 1;
    assert(eventfd_write_bytes(&e, &value, 8, &task) == 8);
    assert(e.count == 1 && yields == 2);
    e.nonblock = 1; e.count = UINT64_MAX - 1;
    assert(eventfd_write_bytes(&e, &value, 8, &task) == -EAGAIN);
    e.count = 0; value = UINT64_MAX - 1;
    assert(eventfd_write_bytes(&e, &value, 8, &task) == 8);
    assert(e.count == UINT64_MAX - 1);
    value = UINT64_MAX;
    assert(eventfd_write_bytes(&e, &value, 8, &task) == -EINVAL);
    puts("PASS: eventfd block/wake ordering and counter limit");
}
'''

with tempfile.TemporaryDirectory(prefix="axon-eventfd-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    (tmp / "test.c").write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(tmp / "test.c"),
                    "-o", str(tmp / "test")], check=True)
    subprocess.run([str(tmp / "test")], check=True)
