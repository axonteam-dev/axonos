#!/usr/bin/env python3
"""Verify the inode allocation hint wraps and never hides earlier free slots."""
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1] / "fs/virt/ext2.c").read_text()
start = src.index("static uint32_t e2_alloc_inode(struct ext2_mount *m) {")
end = src.index("\n}\n", start) + 3
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
struct ext2_group_desc { uint32_t bg_inode_bitmap; unsigned bg_free_inodes_count; };
struct ext2_mount {
    uint32_t block_size, last_alloc_inode, inodes_per_group, groups, first_ino;
    struct { uint32_t s_inodes_count, s_free_inodes_count; } sb;
};
static unsigned char bitmap[2];
static unsigned scans[2];
static int fail_bitmap, fail_group, group_writes;
static void *kmalloc(size_t n) { return malloc(n); }
static void kfree(void *p) { free(p); }
static int e2_read_gd(struct ext2_mount *m, uint32_t g, struct ext2_group_desc *gd) {
    (void)m; assert(g < 2); scans[g]++;
    gd->bg_inode_bitmap = g; gd->bg_free_inodes_count = 1; return 0;
}
static int e2_write_gd(struct ext2_mount *m, uint32_t g, const struct ext2_group_desc *gd) {
    (void)m; (void)g; (void)gd; group_writes++; return fail_group ? -1 : 0;
}
static int e2_bread(struct ext2_mount *m, uint32_t b, void *p) {
    (void)m; *(unsigned char *)p = bitmap[b]; return 0;
}
static int e2_bwrite(struct ext2_mount *m, uint32_t b, const void *p) {
    (void)m; bitmap[b] = *(const unsigned char *)p; return fail_bitmap ? -1 : 0;
}
''' + src[start:end] + r'''
int main(void) {
    struct ext2_mount m = { .block_size=1, .inodes_per_group=8, .groups=2,
                            .first_ino=3, .sb={14, 3} };
    bitmap[0] = 0xff; bitmap[1] = 0xfb; /* inode 11 */
    assert(e2_alloc_inode(&m) == 11 && m.last_alloc_inode == 11);
    bitmap[0] &= ~(1u << 3); /* inode 4, before cursor */
    bitmap[1] &= ~(1u << 4); /* inode 13, after cursor */
    scans[0] = scans[1] = 0;
    assert(e2_alloc_inode(&m) == 13 && scans[0] == 0);
    assert(e2_alloc_inode(&m) == 4); /* wrap across groups */
    bitmap[0] &= ~(1u << 2); /* inode 3, before cursor in same group */
    assert(e2_alloc_inode(&m) == 3);
    assert(e2_alloc_inode(&m) == 0);
    m.last_alloc_inode = 14; bitmap[0] &= ~(1u << 5);
    assert(e2_alloc_inode(&m) == 6); /* end-of-filesystem wrap */
    bitmap[0] = 0xf3; m.last_alloc_inode = 2; fail_bitmap = 1; group_writes = 0;
    assert(e2_alloc_inode(&m) == 0 && bitmap[0] == 0xf7 && group_writes == 0);
    bitmap[0] = 0xf3; fail_bitmap = 0; fail_group = 1; group_writes = 0;
    assert(e2_alloc_inode(&m) == 0 && bitmap[0] == 0xf7 && group_writes == 1);
}
'''
with tempfile.TemporaryDirectory(prefix="ext2-inode-wrap-", dir="/tmp/opencode") as tmp:
    source, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    source.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: inode allocation hint wraps without hiding free inodes")
