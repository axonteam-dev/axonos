#!/usr/bin/env python3
"""Truncation clears cached suffixes without disturbing other inodes."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "mm/pagecache.c").read_text()
start = src.index("void pagecache_zero_from(")
end = src.index("\n}\n", start) + 2
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define PAGECACHE_BUCKETS 2
typedef int mm_dm_ctx_t;
typedef int spinlock_t;
struct pagecache_ent {
    uint64_t backing_id, page_index, pa;
    struct pagecache_ent *next;
};
static spinlock_t g_pc_lock;
static struct pagecache_ent *g_pc_bucket[PAGECACHE_BUCKETS];
static mm_dm_ctx_t mm_enter_direct_map(void) { return 0; }
static void mm_leave_direct_map(mm_dm_ctx_t ctx) { (void)ctx; }
static void acquire_irqsave(spinlock_t *l, unsigned long *f) { (void)l; *f = 0; }
static void release_irqrestore(spinlock_t *l, unsigned long f) { (void)l; (void)f; }
''' + src[start:end] + r'''
int main(void) {
    unsigned char a[4096], b[4096], other[4096];
    memset(a, 1, sizeof(a)); memset(b, 2, sizeof(b)); memset(other, 3, sizeof(other));
    struct pagecache_ent x = {7, 0, (uintptr_t)a, 0};
    struct pagecache_ent y = {7, 2, (uintptr_t)b, &x};
    struct pagecache_ent z = {8, 2, (uintptr_t)other, 0};
    g_pc_bucket[0] = &y; g_pc_bucket[1] = &z;
    pagecache_zero_from(7, 5);
    for (size_t i = 0; i < 4096; i++) {
        assert(a[i] == (i < 5 ? 1 : 0));
        assert(b[i] == 0);
        assert(other[i] == 3);
    }
    pagecache_zero_from(7, 0);
    for (size_t i = 0; i < 4096; i++) assert(a[i] == 0);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-pagecache-zero-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: cached truncation clears suffixes and preserves other inodes")
