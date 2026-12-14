#!/usr/bin/env python3
"""Test the actual syscall helper for OPENMOUNT with controlled VFS stubs."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "syscall/dispatch/syscall_dispatch.c").read_text()
start = source.index("static int syscall_autofs_openmount(")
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
struct fs_file { int marker; };
static struct fs_file f;
static int release_count, next_fd = 9;
static const char *task_fs_root(thread_t *t) { (void)t; return "/"; }
static void resolve_kernel_path(thread_t *t, const char *p, char *out, size_t n)
{ (void)t; snprintf(out, n, "%s", p); }
static struct fs_file *axon_autofs_vfs_control_file(const char *p, uint32_t d, int *error)
{
    if (strcmp(p, "/trigger") || d != 7) { *error = -ENOENT; return NULL; }
    *error = 0; return &f;
}
static int thread_fd_alloc_cloexec(struct fs_file *file)
{ assert(file == &f); return next_fd; }
static void fs_file_free(struct fs_file *file)
{ assert(file == &f); release_count++; }
""" + helper + r"""
int main(void) {
    union { uint64_t align; char bytes[sizeof(struct axon_autofs_dev_ioctl) + 512]; } b;
    struct axon_autofs_dev_ioctl *p = (void *)b.bytes;
    thread_t t = { .cwd = "/" };
    axon_init_autofs_dev_ioctl(p);
    strcpy(p->path, "/trigger");
    p->openmount.devid = 7;
    assert(syscall_autofs_openmount(&t, p) == 0 && p->ioctlfd == 9);
    assert(!release_count);
    axon_init_autofs_dev_ioctl(p); strcpy(p->path, "/trigger");
    p->openmount.devid = 7; next_fd = -EMFILE;
    assert(syscall_autofs_openmount(&t, p) == -EMFILE);
    assert(p->ioctlfd == -1 && release_count == 1);
    axon_init_autofs_dev_ioctl(p); strcpy(p->path, "/trigger");
    p->openmount.devid = 8;
    assert(syscall_autofs_openmount(&t, p) == -ENOENT && p->ioctlfd == -1);
    p->openmount.devid = 0;
    assert(syscall_autofs_openmount(&t, p) == -EINVAL);
    puts("PASS: OPENMOUNT device matching, CLOEXEC install and failure cleanup");
}
"""
with tempfile.TemporaryDirectory(prefix="axon-autofs-openmount-", dir="/tmp/opencode") as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-I", str(root / "inc"),
                    str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
