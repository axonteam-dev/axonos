#!/usr/bin/env python3
"""Overlay upper/lower objects must not collide on a shared st_dev."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "fs/virt/overlayfs.c").read_text()
start = src.index("int overlayfs_fill_stat(")
end = src.index("\nint overlayfs_ftruncate(", start)
assert "de.inode = ino;" in src
assert "name, de->file_type, 0);" in src
program = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifndef S_IFDIR
#define S_IFDIR 0040000
#endif
enum { OV_LAYER_MERGED_DIR, OV_LAYER_UPPER, OV_LAYER_LOWER };
struct fs_file { const char *path; void *driver_private; };
struct overlay_file_handle { int layer; struct fs_file *inner; size_t dir_blob_len; };
static struct fs_file backing;
static int upper_exists;
static int ov_upper_open(const char *p, struct fs_file **f) {
    (void)p; if (!upper_exists) return -1; *f = &backing; return 0;
}
static int squashfs_open_path(const char *p, struct fs_file **f) {
    (void)p; *f = &backing; return 0;
}
static int vfs_fstat(struct fs_file *f, struct stat *s) {
    (void)f; memset(s, 0, sizeof(*s)); s->st_ino = 15; return 0;
}
static int squashfs_fill_stat(struct fs_file *f, struct stat *s) {
    return vfs_fstat(f, s);
}
static void ov_release_inner(struct fs_file *f) { (void)f; }
''' + src[start:end] + r'''
int main(void) {
    struct overlay_file_handle h = { .layer = OV_LAYER_MERGED_DIR };
    struct fs_file f = { .path = "/etc", .driver_private = &h };
    struct stat upper, lower, hardlink;
    upper_exists = 1; assert(!overlayfs_fill_stat(&f, &upper));
    upper_exists = 0; assert(!overlayfs_fill_stat(&f, &lower));
    assert(upper.st_dev == lower.st_dev && upper.st_ino != lower.st_ino);
    assert(upper.st_ino == (1ULL << 32 | 15) && lower.st_ino == 15);
    h.layer = OV_LAYER_UPPER; h.inner = &backing;
    assert(!overlayfs_fill_stat(&f, &hardlink));
    assert(hardlink.st_ino == upper.st_ino);
    h.layer = OV_LAYER_LOWER;
    assert(!overlayfs_fill_stat(&f, &hardlink));
    assert(hardlink.st_ino == lower.st_ino);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-overlay-inode-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: overlay layers have distinct inode identities; same-layer links agree")
