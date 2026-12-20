#!/usr/bin/env python3
"""Cached-page range transfers preserve holes and distinct inode generations."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "mm/pagecache.c").read_text()
start = src.index("static int pc_copy_present(")
end = src.index("\n/* A short read need not mean EOF.", start)
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
typedef int mm_dm_ctx_t;
typedef int spinlock_t;
struct pagecache_ent { uint64_t pa, last_used; unsigned referenced; };
static spinlock_t g_pc_lock;
static uint64_t g_pc_tick;
static unsigned char page0[4096], page1[4096];
static struct pagecache_ent e0, e1;
static struct pagecache_ent *pc_find_locked(uint64_t id, uint64_t gen, uint64_t index) {
    if (id != 7 || gen != 9) return 0;
    return index == 0 ? &e0 : index == 1 ? &e1 : 0;
}
static mm_dm_ctx_t mm_enter_direct_map(void) { return 0; }
static void mm_leave_direct_map(mm_dm_ctx_t c) { (void)c; }
static void acquire_irqsave(spinlock_t *l, unsigned long *f) { (void)l; *f = 0; }
static void release_irqrestore(spinlock_t *l, unsigned long f) { (void)l; (void)f; }
''' + src[start:end] + r'''
int main(void) {
    memset(page0, 'a', sizeof(page0)); memset(page1, 'b', sizeof(page1));
    e0.pa = (uintptr_t)page0; e1.pa = (uintptr_t)page1;
    char out[8]; memset(out, '.', sizeof(out));
    assert(!pagecache_overlay_present(7, 9, 4093, out, 6));
    assert(!memcmp(out, "aaabbb", 6));
    assert(!pagecache_update_present(7, 9, 4094, "xyzw", 4));
    assert(page0[4094] == 'x' && page0[4095] == 'y');
    assert(page1[0] == 'z' && page1[1] == 'w');
    memset(out, '.', sizeof(out));
    assert(!pagecache_overlay_present(7, 8, 0, out, sizeof(out)));
    assert(!memcmp(out, "........", 8));
    assert(!pagecache_overlay_present(7, 9, 8192, out, sizeof(out)));
    assert(!memcmp(out, "........", 8));
    assert(pagecache_overlay_present(0, 9, 0, out, 1) == -1);
    assert(pagecache_overlay_present(7, 9, UINT64_MAX, out, 2) == -1);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-pagecache-copy-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: cached range copy handles boundaries, holes and inode generations")
