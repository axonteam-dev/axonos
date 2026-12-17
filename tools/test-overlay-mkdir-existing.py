#!/usr/bin/env python3
"""mkdir must not shadow lower files or symlinks in the live-root overlay."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "fs/virt/overlayfs.c").read_text()
start = source.index("static int overlay_mkdir(")
end = source.index("\nstatic ssize_t overlay_read(", start)
function = source[start:end]

program = r"""
#include <assert.h>
#include <stddef.h>
struct fs_file { int type; };
static struct fs_file upper_file, lower_file;
static int overlay_active = 1, whiteout, upper_exists, lower_exists, mkdir_calls;
static int ramfs_path_is_whiteout(const char *p) { (void)p; return whiteout; }
static int ramfs_remove(const char *p) { (void)p; whiteout = 0; upper_exists = 0; return 0; }
static int ov_upper_open(const char *p, struct fs_file **f) {
    (void)p; if (!upper_exists) return -1; *f = &upper_file; return 0;
}
static int squashfs_open_path(const char *p, struct fs_file **f) {
    (void)p; if (!lower_exists) return -1; *f = &lower_file; return 0;
}
static void ov_release_inner(struct fs_file *f) { (void)f; }
static int ov_ensure_parent_upper(const char *p) { (void)p; return 0; }
static int ov_upper_mkdir(const char *p) { (void)p; mkdir_calls++; return 0; }
""" + function + r"""
int main(void) {
    lower_exists = 1; /* lower symlink, regular file or directory */
    assert(overlay_mkdir("/var/run") == -4 && mkdir_calls == 0);
    lower_exists = 0;
    upper_exists = 1; /* upper non-directory also yields EEXIST */
    assert(overlay_mkdir("/var/run") == -4 && mkdir_calls == 0);
    upper_exists = 0;
    lower_exists = 1;
    whiteout = 1; /* deleted lower entry can be recreated */
    assert(overlay_mkdir("/var/run") == 0 && mkdir_calls == 1);
    lower_exists = 0;
    assert(overlay_mkdir("/new") == 0 && mkdir_calls == 2);
}
"""

with tempfile.TemporaryDirectory(prefix="axon-overlay-mkdir-", dir="/tmp/opencode") as tmp:
    test = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    test.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(test), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: overlay mkdir preserves existing lower entries")
