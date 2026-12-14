#!/usr/bin/env python3
"""Exercise the actual VFS nofollow rewalk after an automount READY."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "fs/fs.c").read_text()
start = source.index("struct fs_file *fs_open_nofollow(")
end = source.index("\n}\n", start) + 3
function = source[start:end]
program = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { int fs_open_error; } thread_t;
struct fs_file { void *fs_private; const char *path; int refcount; };
struct fs_driver_ops {
    int (*open)(const char *, struct fs_file **);
    int open_rewalk_eagain, open_returns_errno;
};
struct fs_driver { struct fs_driver_ops *ops; };
static thread_t task;
static int calls, forever, fail_errno;
static struct fs_file returned;
static int open_mount(const char *path, struct fs_file **file) {
    assert(!strcmp(path, "/trigger"));
    if (fail_errno) { calls++; return -fail_errno; }
    if (++calls == 1 || forever) return -11;
    *file = &returned; return 0;
}
static struct fs_driver_ops ops = { open_mount, 1, 1 };
static struct fs_driver driver = { &ops };
static struct fs_driver *g_drivers[1];
static int g_drivers_count;
static thread_t *thread_current(void) { return &task; }
static int fs_private_source_denied(const char *p) { (void)p; return 0; }
static int fs_translate_mount_path(const char *p, char *out, size_t n)
{ assert(strlen(p) < n); strcpy(out, p); return 0; }
static struct fs_driver *fs_match_mount(const char *p) { (void)p; return &driver; }
static int fs_file_set_user_path(struct fs_file *f, const char *p)
{ f->path = p; return 0; }
static int fs_file_mark_opened(struct fs_file *f) { (void)f; return 0; }
static void fs_file_free(struct fs_file *f) { (void)f; }
""" + function + r"""
int main(void) {
    assert(fs_open_nofollow("/trigger") == &returned);
    assert(calls == 2 && task.fs_open_error == 0);
    calls = 0; forever = 1;
    assert(fs_open_nofollow("/trigger") == NULL);
    assert(calls == 9 && task.fs_open_error == 40);
    calls = 0; forever = 0; fail_errno = 19;
    assert(fs_open_nofollow("/trigger") == NULL);
    assert(calls == 1 && task.fs_open_error == 19);
    puts("PASS: VFS automount rewalk and bounded retry");
}
"""
with tempfile.TemporaryDirectory(prefix="axon-autofs-rewalk-", dir="/tmp/opencode") as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
