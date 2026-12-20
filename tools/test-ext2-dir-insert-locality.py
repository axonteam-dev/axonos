#!/usr/bin/env python3
"""Sequential ext2 inserts prefer the last directory block, but reuse holes."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "fs/virt/ext2.c").read_text()
def function(name):
    start = src.index(f"static int {name}(")
    return src[start:src.index("\n}\n", start) + 2]

program = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
struct ext2_dir_entry { uint32_t inode; uint16_t rec_len; uint8_t name_len, file_type; };
struct ext2_inode { uint32_t i_size, i_blocks, i_flags, blocks[12]; };
struct ext2_mount { uint32_t block_size; };
static unsigned char blocks[12][512];
static unsigned reads, allocs;
static void *kmalloc(size_t n) { return malloc(n); }
static void kfree(void *p) { free(p); }
static uint32_t e2_get_block(struct ext2_mount *m, struct ext2_inode *i, uint32_t b) {
    (void)m; return i->blocks[b];
}
static int e2_set_block(struct ext2_mount *m, struct ext2_inode *i, uint32_t b, uint32_t p) {
    (void)m; i->blocks[b] = p; return 0;
}
static uint32_t e2_alloc_block(struct ext2_mount *m) { (void)m; allocs++; return 11; }
static int e2_bread(struct ext2_mount *m, uint32_t b, void *out) {
    (void)m; reads++; memcpy(out, blocks[b], 512); return 0;
}
static int e2_bwrite(struct ext2_mount *m, uint32_t b, const void *in) {
    (void)m; memcpy(blocks[b], in, 512); return 0;
}
static int e2_write_inode(struct ext2_mount *m, uint32_t n, struct ext2_inode *i) {
    (void)m; (void)n; (void)i; return 0;
}
''' + function("e2_valid_dirent") + "\n" + function("e2_dir_add") + r'''
int main(void) {
    struct ext2_mount m = {512};
    struct ext2_inode dir = {.i_size = 5120, .i_blocks = 10};
    char name[256]; memset(name, 'a', 255); name[255] = 0;
    for (unsigned i = 0; i < 10; i++) {
        dir.blocks[i] = i + 1;
        struct ext2_dir_entry *de = (void *)blocks[i+1];
        de->inode = i+2; de->rec_len = 512; de->name_len = 255;
    }
    ((struct ext2_dir_entry *)blocks[10])->name_len = 1;
    assert(!e2_dir_add(&m, 1, &dir, name, 30, 1));
    assert(reads == 1 && allocs == 0);
    memset(blocks[10], 0, 512);
    struct ext2_dir_entry *last = (void *)blocks[10];
    last->inode = 20; last->rec_len = 512; last->name_len = 255;
    ((struct ext2_dir_entry *)blocks[1])->inode = 0;
    reads = 0;
    assert(!e2_dir_add(&m, 1, &dir, name, 31, 1));
    assert(reads == 2 && allocs == 0);
    assert(((struct ext2_dir_entry *)blocks[1])->inode == 31);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-ext2-dir-local-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: ext2 inserts need one read when last block has space and reuse earlier holes")
