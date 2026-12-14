#!/usr/bin/env python3
"""Exercise the actual Xorg wait-present gate without changing wait semantics."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "syscall/dispatch/syscall_dispatch.c").read_text()
start = source.index("static void console_graphics_wait_present(")
end = source.index("\n#ifndef S_IFSOCK", start)
helper = source[start:end]
program = r'''
#include <stdint.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
typedef struct { int owner; } thread_t;
static int graphics;
static uint64_t now;
static unsigned presents;
static int video_kd_graphics(void) { return graphics; }
static int console_graphics_owned_by(thread_t *t) { return t && t->owner; }
static uint64_t time_monotonic_ms(void) { return now; }
static void fbdev_sync_user_frontbuffer(void) {
    __atomic_fetch_add(&presents, 1, __ATOMIC_RELAXED);
}
''' + helper + r'''
static thread_t owner = {1}, other = {0};
static void *worker(void *arg) {
    (void)arg;
    for (unsigned i = 0; i < 10000; i++)
        console_graphics_wait_present(&owner);
    return 0;
}
int main(void) {
    console_graphics_wait_present(&owner);
    assert(!presents);
    graphics = 1;
    console_graphics_wait_present(&other);
    console_graphics_wait_present(0);
    assert(!presents);
    console_graphics_wait_present(&owner);
    assert(presents == 1);
    now = 15; console_graphics_wait_present(&owner); assert(presents == 1);
    now = 16; console_graphics_wait_present(&owner); assert(presents == 2);
    now = 32; console_graphics_wait_present(&owner); assert(presents == 3);
    /* A large clock jump must not replay old frames or change wait timeouts. */
    now = 100000; console_graphics_wait_present(&owner); assert(presents == 4);
    now += 16;
    pthread_t a, b;
    assert(!pthread_create(&a, 0, worker, 0));
    assert(!pthread_create(&b, 0, worker, 0));
    assert(!pthread_join(a, 0)); assert(!pthread_join(b, 0));
    assert(presents == 5);
    puts("PASS: 16ms presentation budget, owner-only, no concurrent duplicate kicks");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-present-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-pthread", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
