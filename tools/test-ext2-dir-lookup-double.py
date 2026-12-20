#!/usr/bin/env python3
"""Directory lookup follows double-indirect blocks and rejects bad entries."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "fs/virt/ext2.c").read_text()

def extract(signature):
    start = src.index(signature)
    brace = src.index("{", start)
    depth = 0
    for end in range(brace, len(src)):
        depth += (src[end] == "{") - (src[end] == "}")
        if not depth:
            return src[start:end + 1]
    raise ValueError(signature)

program = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
struct ext2_mount { uint32_t block_size; };
struct ext2_inode { uint16_t i_mode; uint32_t i_size; };
struct ext2_dir_entry {
    uint32_t inode; uint16_t rec_len; uint8_t name_len, file_type;
};
static uint32_t target = 300, bad = UINT32_MAX;
static void *kmalloc(size_t n) { return malloc(n); }
static void kfree(void *p) { free(p); }
static uint32_t e2_get_block(struct ext2_mount *m, struct ext2_inode *d, uint32_t i) {
    (void)m; (void)d; return i + 1;
}
static int e2_bread(struct ext2_mount *m, uint32_t block, void *out) {
    memset(out, 0, m->block_size);
    struct ext2_dir_entry *e = out;
    e->rec_len = block - 1 == bad ? 3 : (uint16_t)m->block_size;
    if (block - 1 == target) {
        e->inode = 1234; e->name_len = 6; e->file_type = 1;
        memcpy((char *)out + sizeof(*e), "needle", 6);
    }
    return 0;
}
''' + extract("static int e2_valid_dirent(") + '\n' + \
    extract("static int e2_dir_lookup(") + r'''
int main(void) {
    struct ext2_mount m = {1024};
    struct ext2_inode d = {0x4000, 301 * 1024};
    uint32_t ino = 0; uint8_t type = 0;
    assert(e2_dir_lookup(&m, &d, "needle", &ino, &type) == 0);
    assert(ino == 1234 && type == 1);
    assert(e2_dir_lookup(&m, &d, "missing", &ino, &type) == -1);
    bad = 270;
    assert(e2_dir_lookup(&m, &d, "needle", &ino, &type) == -2);
    bad = UINT32_MAX; d.i_size = UINT32_MAX;
    assert(e2_dir_lookup(&m, &d, "needle", &ino, &type) == -2);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-ext2-dir-double-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: ext2 lookup handles double-indirect directories and corrupt entries")
