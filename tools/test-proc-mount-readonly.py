#!/usr/bin/env python3
"""Verify proc mount views expose the VFS per-mount read-only flag."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "fs/virt/procfs.c").read_text()
start = src.index("static ssize_t procfs_show_mounts(")
end = src.index("/* Linux /proc/modules", start)
program = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
static int fs_mount_count(void) { return 2; }
static int fs_mount_get(int i, char *path, size_t np, char *drv, size_t nd) {
    snprintf(path, np, "%s", i ? "/mnt/disk" : "/");
    snprintf(drv, nd, "%s", i ? "ext2" : "overlay");
    return 0;
}
static int fs_mount_get_source(int i, char *src, size_t n) {
    snprintf(src, n, "%s", i ? "/dev/sda1" : "overlay");
    return 0;
}
static int fs_mount_is_readonly(const char *path) {
    return strcmp(path, "/mnt/disk") == 0;
}
static const char *procfs_mount_fstype(const char *drv, int root) {
    (void)root; return drv;
}
''' + src[start:end] + r'''
int main(void) {
    char buf[2048] = {0};
    assert(procfs_show_mounts(buf, sizeof(buf)-1, NULL) > 0);
    assert(strstr(buf, "overlay / overlay rw,relatime"));
    assert(strstr(buf, "/dev/sda1 /mnt/disk ext2 ro,relatime"));
    memset(buf, 0, sizeof(buf));
    assert(procfs_show_mountinfo(buf, sizeof(buf)-1, NULL) > 0);
    assert(strstr(buf, "/mnt/disk ro,relatime"));
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-proc-mount-", dir="/tmp/opencode") as tmp:
    c, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(c), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: proc mount views report the VFS read-only mount flag")
