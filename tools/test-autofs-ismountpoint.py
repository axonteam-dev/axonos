#!/usr/bin/env python3
"""Exercise the real no-fd autofs ISMOUNTPOINT syscall helper."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "syscall/dispatch/syscall_dispatch.c").read_text()
start = source.index("static int syscall_autofs_ismountpoint(")
end = source.index("\n}\n", start) + 3
helper = source[start:end]
program = r"""
#include <autofs_ioctl.h>
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { char cwd[256]; } thread_t;
struct fs_file { int dummy; };
struct axon_autofs_mount;
static struct axon_autofs_mount *axon_autofs_vfs_file_runtime(struct fs_file *f)
{ (void)f; return NULL; }
struct fs_driver_ops { const char *name; };
struct fs_driver { struct fs_driver_ops *ops; };
struct stat { uint64_t st_dev; };
static struct fs_file file;
static struct fs_driver_ops ops = { "tmpfs" };
static struct fs_driver driver = { &ops };
static uint64_t device = 7;
static struct fs_file *thread_fd_take_ref(thread_t *t, int fd)
{ (void)t; return fd == 10 ? &file : 0; }
static void fs_file_free(struct fs_file *f) { assert(f == &file); }
static const char *task_fs_root(thread_t *t) { (void)t; return "/"; }
static void resolve_kernel_path(thread_t *t, const char *in, char *out, size_t n)
{ (void)t; snprintf(out, n, "%s", in); }
static int fs_resolve_symlink_path(const char *in, char *out, size_t n)
{ if (!strcmp(in, "/missing")) return -1; snprintf(out, n, "%s", in); return 0; }
static int vfs_stat(const char *path, struct stat *s)
{ (void)path; s->st_dev = device; return 0; }
static struct fs_driver *fs_get_mount_driver_exact(const char *path)
{ return !strcmp(path, "/mount") ? &driver : 0; }
""" + helper + r"""
int main(void) {
    union { uint64_t align; char bytes[sizeof(struct axon_autofs_dev_ioctl) + 512]; } b;
    struct axon_autofs_dev_ioctl *p = (void *)b.bytes;
    thread_t t = { .cwd = "/" };
    axon_init_autofs_dev_ioctl(p);
    strcpy(p->path, "/mount");
    assert(syscall_autofs_ismountpoint(&t, p) == 1);
    assert(p->ismountpoint.out.devid == 7);
    assert(p->ismountpoint.out.magic == 0x01021994);
    axon_init_autofs_dev_ioctl(p); strcpy(p->path, "/file");
    assert(syscall_autofs_ismountpoint(&t, p) == 0);
    assert(p->ismountpoint.out.devid == 7 && !p->ismountpoint.out.magic);
    device = (5ULL << 8) | (0x234ULL & 0xff) | ((0x234ULL & ~0xffULL) << 12);
    axon_init_autofs_dev_ioctl(p); strcpy(p->path, "/mount");
    assert(syscall_autofs_ismountpoint(&t, p) == 1);
    assert(p->ismountpoint.out.devid == device);
    ops.name = "unknown";
    axon_init_autofs_dev_ioctl(p); strcpy(p->path, "/mount");
    assert(syscall_autofs_ismountpoint(&t, p) == -EOPNOTSUPP);
    ops.name = "tmpfs";
    axon_init_autofs_dev_ioctl(p); strcpy(p->path, "/missing");
    assert(syscall_autofs_ismountpoint(&t, p) == -ENOENT);
    p->ioctlfd = 10;
    assert(syscall_autofs_ismountpoint(&t, p) == -EINVAL);
    p->ioctlfd = -1; p->ismountpoint.in.type = 2;
    assert(syscall_autofs_ismountpoint(&t, p) == -EOPNOTSUPP);
    puts("PASS: no-fd autofs ISMOUNTPOINT path, magic and errors");
}
"""
with tempfile.TemporaryDirectory(prefix="axon-autofs-ismount-", dir="/tmp/opencode") as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-I", str(root / "inc"),
                    str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
