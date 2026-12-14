#!/usr/bin/env python3
"""Race the actual fd retain/close/dup helpers using a shared host fd table."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "cpu/thread/thread.c").read_text()
start = source.index("/* Thread fd slots mirror the process table")
end = source.index("\nint thread_fd_isatty(", start)
helpers = source[start:end]

program = r"""
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define THREAD_MAX_FD 16
#define FS_TYPE_PIPE 3
#define THREAD_RUNNING 1
#define devel_printf(...) ((void)0)
struct fs_file { int refcount, fd_refcount, type; void *driver_private; };
typedef struct process {
    struct fs_file *fds[THREAD_MAX_FD];
    int fd_cloexec[THREAD_MAX_FD];
    uint64_t rlim_nofile_cur;
} process_t;
typedef struct thread {
    process_t *process;
    struct fs_file *fds[THREAD_MAX_FD];
    int ring, state;
    uint64_t tid;
} thread_t;
static pthread_mutex_t sched_lock = PTHREAD_MUTEX_INITIALIZER;
static thread_t *threads[2];
static int thread_count = 2;
static void acquire_irqsave(pthread_mutex_t *l, unsigned long *flags)
{ *flags = 0; assert(!pthread_mutex_lock(l)); }
static void release_irqrestore(pthread_mutex_t *l, unsigned long flags)
{ (void)flags; assert(!pthread_mutex_unlock(l)); }
static void fs_file_get(struct fs_file *f)
{ __atomic_add_fetch(&f->refcount, 1, __ATOMIC_SEQ_CST); }
static void fs_file_free(struct fs_file *f)
{ if (__atomic_sub_fetch(&f->refcount, 1, __ATOMIC_SEQ_CST) == 0) free(f); }
static void fs_file_fd_open(struct fs_file *f)
{ __atomic_add_fetch(&f->fd_refcount, 1, __ATOMIC_SEQ_CST); }
static int fs_file_fd_close(struct fs_file *f)
{ return __atomic_sub_fetch(&f->fd_refcount, 1, __ATOMIC_SEQ_CST); }
static thread_t *current;
static thread_t *thread_current(void) { return current; }
static thread_t *thread_get_current_user(void) { return current; }
""" + helpers + r"""
static process_t proc = { .rlim_nofile_cur = THREAD_MAX_FD };
static thread_t a = { .process = &proc, .ring = 3, .state = THREAD_RUNNING };
static thread_t b = { .process = &proc, .ring = 3, .state = THREAD_RUNNING };
static void *reader(void *unused)
{
    (void)unused;
    for (int i = 0; i < 200000; ++i) {
        struct fs_file *f = thread_fd_take_ref(&b, 3);
        if (f) { assert(f->type == 123); fs_file_free(f); }
    }
    return NULL;
}
int main(void)
{
    threads[0] = &a; threads[1] = &b; current = &a;
    pthread_t t;
    assert(!pthread_create(&t, NULL, reader, NULL));
    for (int i = 0; i < 50000; ++i) {
        struct fs_file *f = calloc(1, sizeof(*f));
        assert(f);
        f->refcount = f->fd_refcount = 1; f->type = 123;
        unsigned long flags;
        acquire_irqsave(&sched_lock, &flags);
        proc.fds[3] = a.fds[3] = f;
        release_irqrestore(&sched_lock, flags);
        int n = thread_fd_dup_min(&a, 3, 4, 1);
        assert(n == 4 && proc.fd_cloexec[4]);
        assert(thread_fd_close_cloexec_for(&a, 3) == -1);
        assert(thread_fd_close_cloexec_for(&a, 4) == 0);
        assert(thread_fd_close_for(&a, 3) == 0);
    }
    assert(!pthread_join(t, NULL));
    puts("PASS: fd retain races close and duplicate under shared lock");
}
"""

with tempfile.TemporaryDirectory(prefix="axon-fd-retain-", dir="/tmp/opencode") as tmp:
    src = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-variable", "-pthread", "-fsanitize=address,undefined",
                    str(src), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
