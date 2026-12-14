#!/usr/bin/env python3
"""Host-test the actual autofs ioctl branch with controlled uaccess stubs."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / "syscall/dispatch/syscall_dispatch.c").read_text()
start = source.index("            if (devfs_is_autofs_control(f)) {")
end = source.index("\n#endif", start)
branch = source[start:end]

program = r'''
#include <autofs_ioctl.h>
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#define AXON_CAP_SYS_ADMIN 21
struct fs_file { int autofs; };
typedef struct { int admin; } thread_t;
static int closed_fd = -1;
static int thread_fd_close_for(thread_t *cur, int fd) {
    (void)cur;
    if (fd != 42) return -1;
    closed_fd = fd;
    return 0;
}
static int devfs_is_autofs_control(struct fs_file *f) { return f->autofs; }
static int syscall_task_capable(thread_t *cur, unsigned cap) {
    assert(cap == AXON_CAP_SYS_ADMIN); return cur->admin;
}
static int copy_from_user_raw(void *dst, const void *src, size_t len) {
    if (src == (void *)1) return -1;
    memcpy(dst, src, len); return 0;
}
static int copy_to_user_safe(void *dst, const void *src, size_t len) {
    if (dst == (void *)1) return -1;
    memcpy(dst, src, len); return 0;
}
static void *kmalloc(size_t n) { return malloc(n); }
static void kfree(void *p) { free(p); }
static long ret_err(int e) { return -e; }
static int syscall_autofs_ismountpoint(thread_t *cur, struct axon_autofs_dev_ioctl *p) {
    (void)cur;
    p->ismountpoint.out.magic = 0x1234;
    return 1;
}
static int syscall_autofs_openmount(thread_t *cur, struct axon_autofs_dev_ioctl *p) {
    (void)cur; (void)p; return -ENOENT;
}
static int syscall_autofs_mount_command(thread_t *cur, unsigned request,
                                        struct axon_autofs_dev_ioctl *p) {
    (void)cur; (void)request; (void)p; return -EBADF;
}
static long dispatch(struct fs_file *f, thread_t *cur, uint64_t req, void *argp) {
''' + branch + r'''
    return -999;
}
int main(void) {
    struct fs_file file = {1};
    thread_t task = {0};
    struct axon_autofs_dev_ioctl h;
    axon_init_autofs_dev_ioctl(&h);
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_VERSION, &h) == 0);
    assert(h.ver_major == 1 && h.ver_minor == 1);
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_READY, &h) == -EPERM);
    task.admin = 1;
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_READY, &h) == -EBADF);
    union { uint64_t align; char bytes[sizeof(h) + 2]; } buf;
    struct axon_autofs_dev_ioctl *mp = (void *)buf.bytes;
    axon_init_autofs_dev_ioctl(mp); mp->size = sizeof(buf.bytes);
    memcpy(mp->path, "/", 2);
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_ISMOUNTPOINT, mp) == 1);
    assert(mp->ismountpoint.out.magic == 0x1234);
    axon_init_autofs_dev_ioctl(&h); h.ioctlfd = 42;
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_CLOSEMOUNT, &h) == 0);
    assert(closed_fd == 42);
    h.ioctlfd = -1;
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_CLOSEMOUNT, &h) == -EBADF);
    assert(dispatch(&file, &task, 0x1234, &h) == -ENOTTY);
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_VERSION, (void *)1) == -EFAULT);
    h.size = sizeof(h) - 1;
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_VERSION, &h) == -EINVAL);
    h.size = sizeof(h) + 4097;
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_VERSION, &h) == -ENAMETOOLONG);
    axon_init_autofs_dev_ioctl(&h); h.ver_major = 99;
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_VERSION, &h) == -EINVAL);
    file.autofs = 0;
    assert(dispatch(&file, &task, AXON_AUTOFS_DEV_IOCTL_VERSION, &h) == -999);
    puts("PASS: autofs ioctl syscall branch, permissions and uaccess");
}
'''

with tempfile.TemporaryDirectory(prefix="axon-autofs-ioctl-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    (tmp / "test.c").write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-DAUTOFS_PROTOCOL=1", "-I",
                    str(ROOT / "inc"), str(tmp / "test.c"),
                    str(ROOT / "fs/virt/autofs_ioctl.c"), "-o", str(tmp / "test")],
                   check=True)
    subprocess.run([str(tmp / "test")], check=True)
