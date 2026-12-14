#!/usr/bin/env python3
"""Host-test the actual kernel packet pipe writer without booting a guest."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "syscall/dispatch/syscall_dispatch.c").read_text()
start = source.index("int kernel_pipe_write_packet(")
function = source[start:source.index("\n}\n", start) + 3]
program = r'''
#include <assert.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#define EINVAL 22
#define EPIPE 32
#define EAGAIN 11
#define FS_TYPE_PIPE 3
typedef struct {
    char *buf;
    size_t size, head, tail;
    int refcount, reader_waiter_tid;
    int lock;
} pipe_t;
struct fs_file { int type, write; void *driver_private; };
static int unblocked = -1;
static int fs_pipe_is_write_end(const struct fs_file *f) { return f->write; }
static void acquire_irqsave(int *lock, unsigned long *flags) {
    while (__sync_lock_test_and_set(lock, 1)) {}
    *flags = 0;
}
static void release_irqrestore(int *lock, unsigned long flags) {
    (void)flags; assert(*lock); __sync_lock_release(lock);
}
static void thread_unblock(int tid) { unblocked = tid; }
''' + function + r'''
struct writer { struct fs_file *file; char *data; int result; };
static void *write_packet(void *arg) {
    struct writer *w = arg;
    w->result = kernel_pipe_write_packet(w->file, w->data, 300);
    return NULL;
}
int main(void) {
    char buffer[8] = {0};
    pipe_t p = {.buf = buffer, .size = sizeof(buffer), .head = 6, .tail = 6,
                .refcount = 2, .reader_waiter_tid = 42};
    struct fs_file f = {.type = FS_TYPE_PIPE, .write = 1, .driver_private = &p};
    assert(kernel_pipe_write_packet(&f, "abcd", 4) == 0);
    assert(p.head == 2 && buffer[6] == 'a' && buffer[7] == 'b' &&
           buffer[0] == 'c' && buffer[1] == 'd');
    assert(unblocked == 42 && p.reader_waiter_tid == -1);
    char snapshot[8]; memcpy(snapshot, buffer, 8);
    assert(kernel_pipe_write_packet(&f, "efgh", 4) == -EAGAIN);
    assert(p.head == 2 && !memcmp(snapshot, buffer, 8));
    p.refcount = 1;
    assert(kernel_pipe_write_packet(&f, "z", 1) == -EPIPE);
    p.refcount = 2; f.write = 0;
    assert(kernel_pipe_write_packet(&f, "z", 1) == -EINVAL);
    f.write = 1;
    assert(kernel_pipe_write_packet(&f, "12345678", 8) == -EINVAL);
    char big[1024] = {0}, a[300], b[300];
    memset(a, 'A', sizeof(a)); memset(b, 'B', sizeof(b));
    pipe_t q = {.buf = big, .size = sizeof(big), .refcount = 2, .reader_waiter_tid = -1};
    struct fs_file g = {.type = FS_TYPE_PIPE, .write = 1, .driver_private = &q};
    struct writer writers[2] = {{&g, a, -1}, {&g, b, -1}};
    pthread_t threads[2];
    assert(!pthread_create(&threads[0], NULL, write_packet, &writers[0]));
    assert(!pthread_create(&threads[1], NULL, write_packet, &writers[1]));
    assert(!pthread_join(threads[0], NULL));
    assert(!pthread_join(threads[1], NULL));
    assert(writers[0].result == 0 && writers[1].result == 0 && q.head == 600);
    assert((big[0] == 'A' && big[300] == 'B') ||
           (big[0] == 'B' && big[300] == 'A'));
    for (int i = 0; i < 300; i++) {
        assert(big[i] == big[0]);
        assert(big[i + 300] == big[300]);
    }
    puts("PASS: atomic kernel pipe packet, wrap, full and closed reader");
}
'''

with tempfile.TemporaryDirectory(prefix="axon-pipe-", dir="/tmp/opencode") as tmp:
    path = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    path.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread",
                    "-fsanitize=undefined", str(path), "-o", str(binary)],
                   check=True)
    subprocess.run([str(binary)], check=True)
