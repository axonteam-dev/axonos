#!/usr/bin/env python3
"""SquashFS rejects corrupt symlink lengths before allocating memory."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "fs/virt/squashfs.c").read_text()
start = src.index("    if (type == SQUASHFS_SYMLINK_TYPE || type == SQUASHFS_LSYMLINK_TYPE) {",
                  src.index("static int sq_read_inode("))
end = src.index("\n    /* unsupported types", start)
body = src[start:end]
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#define SQUASHFS_SYMLINK_TYPE 3
#define SQUASHFS_LSYMLINK_TYPE 10
struct squashfs_sb { const uint8_t *bytes; size_t length; };
struct squashfs_inode_info {
    uint32_t nlink; uint16_t symlink_size; uint64_t file_size; char *symlink;
};
static size_t allocs, frees, last_size;
static void *kmalloc(size_t n) { allocs++; last_size = n; return malloc(n); }
static void kfree(void *p) { if (p) frees++; free(p); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static int sq_meta_read(struct squashfs_sb *s, uint64_t *block,
                        uint16_t *offset, void *out, size_t n) {
    (void)block;
    if (*offset > s->length || n > s->length - *offset) return -1;
    if (out) memcpy(out, s->bytes + *offset, n);
    *offset += (uint16_t)n;
    return 0;
}
static int test_inode(struct squashfs_sb *s, int type, struct squashfs_inode_info *out) {
    uint64_t block_abs = 0; uint16_t offset = 0;
''' + body + r'''
    return -1;
}
int main(void) {
    uint8_t bytes[32] = {1, 0, 0, 0, 6, 0, 0, 0, 't', 'a', 'r', 'g', 'e', 't'};
    struct squashfs_sb sb = {bytes, sizeof(bytes)};
    struct squashfs_inode_info ino = {0};
    assert(test_inode(&sb, SQUASHFS_SYMLINK_TYPE, &ino) == 0);
    assert(last_size == 7 && ino.symlink_size == 6 && !strcmp(ino.symlink, "target"));
    kfree(ino.symlink); ino.symlink = 0;
    size_t before = allocs;
    bytes[4] = 0; bytes[5] = 0; bytes[6] = 0; bytes[7] = 0x9c;
    assert(test_inode(&sb, SQUASHFS_SYMLINK_TYPE, &ino) == -1 && allocs == before);
    memset(bytes + 4, 0xff, 4);
    assert(test_inode(&sb, SQUASHFS_SYMLINK_TYPE, &ino) == -1 && allocs == before);
    bytes[4] = 6; bytes[5] = bytes[6] = bytes[7] = 0;
    sb.length = 14; /* valid target, missing long-symlink xattr */
    assert(test_inode(&sb, SQUASHFS_LSYMLINK_TYPE, &ino) == -1);
    assert(ino.symlink == 0 && allocs == frees);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-squashfs-symlink-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: oversized or truncated SquashFS symlinks fail without huge allocations or leaks")
