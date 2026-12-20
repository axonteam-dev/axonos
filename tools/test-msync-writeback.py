#!/usr/bin/env python3
"""MS_SYNC writeback must not extend EOF and must flush successful writes."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "mm/user_mmap.c").read_text()
start = src.index("static int msync_writeback_shared(")
end = src.index("\n}\n", start) + 2
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#define FS_TYPE_REG 1
#define USER_MM_EFAULT 14
#define USER_MM_EIO 5
typedef struct { void *mm; } thread_t;
struct fs_file { int type; };
static long file_size;
static int writes, syncs, sync_result, copy_error;
static size_t sizes[2], offsets[2];
static int fbdev_is_fb0_file(struct fs_file *f) { (void)f; return 0; }
static int vfs_fstat(struct fs_file *f, struct stat *st) {
    (void)f; memset(st, 0, sizeof(*st)); st->st_size = file_size; return 0;
}
static int mm_va_leaf_pa(void *m, uint64_t va, uint64_t *pa) {
    (void)m; *pa = va; return 0;
}
static int mm_copy_from_user(void *m, void *out, uint64_t va, size_t n) {
    (void)m; (void)va; memset(out, 0x5a, n); return copy_error;
}
static ssize_t fs_write(struct fs_file *f, const void *buf, size_t n, size_t off) {
    (void)f; (void)buf; assert(writes < 2);
    sizes[writes] = n; offsets[writes] = off; writes++; return (ssize_t)n;
}
static int fs_sync_file(struct fs_file *f) { (void)f; syncs++; return sync_result; }
''' + src[start:end] + r'''
int main(void) {
    thread_t t = {(void *)1};
    struct fs_file f = {FS_TYPE_REG};
    file_size = 4100;
    assert(msync_writeback_shared(&t, &f, 0x1000, 0, 0x1000, 0x3000) == 0);
    assert(writes == 2 && sizes[0] == 4096 && sizes[1] == 4);
    assert(offsets[0] == 0 && offsets[1] == 4096 && syncs == 1);
    writes = syncs = 0; sync_result = -95;
    assert(msync_writeback_shared(&t, &f, 0x1000, 0, 0x1000, 0x2000) == 95);
    assert(writes == 1 && syncs == 1);
    writes = syncs = 0; sync_result = 0; file_size = 0;
    assert(msync_writeback_shared(&t, &f, 0x1000, 0, 0x1000, 0x2000) == 0);
    assert(!writes && !syncs);
    file_size = 100; copy_error = 1;
    assert(msync_writeback_shared(&t, &f, 0x1000, 0, 0x1000, 0x2000) == USER_MM_EFAULT);
    assert(!writes && !syncs);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-msync-wb-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: MS_SYNC clips writeback at EOF and propagates flush failures")
