#!/usr/bin/env python3
"""Exercise the actual VFS open-refcount initialization with shared handles."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "fs/fs.c").read_text()
start = source.index("static int fs_file_mark_opened(")
end = source.index("\n}\n", start) + 3
mark_opened = source[start:end]

program = r"""
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

struct fs_file { int refcount; const char *path; uint64_t mount_device; };
typedef struct { int fs_open_error; } thread_t;
static thread_t *thread_current(void) { return 0; }
static int fs_file_account(struct fs_file *file) { (void)file; return 0; }
static uint64_t mounted_device = 42;
static uint64_t fs_get_mount_device(const char *path) { (void)path; return mounted_device; }
""" + mark_opened + r"""

enum { THREADS = 4, ITERATIONS = 50000 };
static struct fs_file shared = { .refcount = 1 };

static void *worker(void *unused)
{
        (void)unused;
        for (int i = 0; i < ITERATIONS; i++) {
                assert(fs_file_mark_opened(&shared) == 0);
                __atomic_add_fetch(&shared.refcount, 1, __ATOMIC_ACQ_REL);
        }
        return 0;
}

int main(void)
{
        struct fs_file fresh = { .path = "/mount" };
        pthread_t threads[THREADS];
        assert(fs_file_mark_opened(0) == -9);
        assert(fs_file_mark_opened(&fresh) == 0);
        assert(fresh.refcount == 1);
        assert(fresh.mount_device == 42);
        mounted_device = 99;
        assert(fs_file_mark_opened(&fresh) == 0);
        assert(fresh.mount_device == 42); /* overmount does not change open handle */
        for (int i = 0; i < THREADS; i++)
                assert(pthread_create(&threads[i], 0, worker, 0) == 0);
        for (int i = 0; i < THREADS; i++)
                assert(pthread_join(threads[i], 0) == 0);
        assert(shared.refcount == 1 + THREADS * ITERATIONS);
        puts("PASS: fresh and shared open refcount initialization");
        return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="axon-open-refcount-") as tmp:
    path = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    path.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-pthread", "-fsanitize=undefined", str(path),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
