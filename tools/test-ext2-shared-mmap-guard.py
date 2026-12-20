#!/usr/bin/env python3
"""Unsupported ext2 shared mmap must fail before MAP_FIXED changes mappings."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "mm/user_mmap.c").read_text()
start = src.index("static int user_mmap_ext2_shared_unsupported(")
end = src.index("\n}\n", start) + 2
guard = src.index("shared_mapping && user_mmap_ext2_shared_unsupported(file)")
assert guard < src.index("user_mmap_unmap_pages(", src.index("uint64_t user_syscall_mmap("))
program = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
struct fs_file { uint64_t backing_id; };
struct fs_driver_ops { const char *name; };
struct fs_driver { struct fs_driver_ops *ops; };
static struct fs_driver *active;
static struct fs_driver *fs_get_file_driver(struct fs_file *f) { (void)f; return active; }
''' + src[start:end] + r'''
int main(void) {
    struct fs_driver_ops ext2 = {"ext2"}, ramfs = {"ramfs"};
    struct fs_driver driver = {&ext2};
    struct fs_file f = {0};
    active = &driver;
    assert(user_mmap_ext2_shared_unsupported(&f));
    /* A cache identity alone does not provide write/truncate coherency. */
    f.backing_id = 1; assert(user_mmap_ext2_shared_unsupported(&f));
    f.backing_id = 0; driver.ops = &ramfs;
    assert(!user_mmap_ext2_shared_unsupported(&f));
    assert(!user_mmap_ext2_shared_unsupported(0));
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-ext2-mmap-guard-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: unsupported ext2 shared mmap is rejected before address-space mutation")
