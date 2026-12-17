#!/usr/bin/env python3
"""Exercise the actual pagecache invalidation and hash lookup on the host."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "mm/pagecache.c").read_text()


def extract(signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for i in range(opening, len(source)):
        depth += (source[i] == "{") - (source[i] == "}")
        if not depth:
            return source[start:i + 1]
    raise ValueError(signature)


program = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#define PAGECACHE_BUCKETS 512
struct pagecache_ent {
    uint64_t backing_id, generation, page_index, pa, last_used;
    int dsm;
    struct pagecache_ent *next, *clock_next, *clock_prev;
    unsigned referenced;
};
static struct pagecache_ent *g_pc_bucket[PAGECACHE_BUCKETS], *g_pc_clock;
static int g_pc_count, g_pc_lock, g_pc_inv_left;
struct thread { unsigned long linux_tgid; };
static __attribute__((unused)) struct thread *thread_current(void) { return NULL; }
static unsigned frame_refcount(uint64_t pa) { return (unsigned)pa; }
static void frame_release(uint64_t pa) { (void)pa; }
static void kfree(void *p) { free(p); }
static void acquire_irqsave(int *lock, unsigned long *flags) { (void)lock; *flags = 0; }
static void release_irqrestore(int *lock, unsigned long flags) { (void)lock; (void)flags; }
#define klogprintf_logonly(...) ((void)0)
'''
for signature in (
    "static unsigned pc_hash(",
    "static struct pagecache_ent *pc_find_locked(",
    "static void pc_clock_add_locked(",
    "static void pc_clock_remove_locked(",
    "void pagecache_invalidate(",
):
    program += "\n" + extract(signature) + "\n"
program += r'''
static struct pagecache_ent *insert(uint64_t id, uint64_t gen, uint64_t pg,
                                    unsigned refs, int dsm)
{
    struct pagecache_ent *e = calloc(1, sizeof(*e));
    unsigned b = pc_hash(id, gen, pg);
    assert(e);
    e->backing_id = id; e->generation = gen; e->page_index = pg;
    e->pa = refs; e->dsm = dsm; e->next = g_pc_bucket[b];
    g_pc_bucket[b] = e; pc_clock_add_locked(e); ++g_pc_count;
    return e;
}
int main(void)
{
    struct pagecache_ent *pinned = insert(42, 1, 0, 2, 0);
    struct pagecache_ent *dsm = insert(42, 1, 1, 1, 1);
    struct pagecache_ent *other = insert(43, 1, 0, 2, 0);
    insert(42, 1, 2, 1, 0); /* unpinned: evicted */
    assert(pc_hash(42, 1, 0) != pc_hash(42, 2, 0));
    pagecache_invalidate(42, 2);
    assert(g_pc_count == 3);
    assert(pc_find_locked(42, 2, 0) == pinned);
    assert(pc_find_locked(42, 2, 1) == dsm);
    assert(!pc_find_locked(42, 1, 0));
    assert(!pc_find_locked(42, 2, 2));
    assert(pc_find_locked(43, 1, 0) == other);
    pagecache_invalidate(42, 3);
    assert(pc_find_locked(42, 3, 0) == pinned);
    assert(pc_find_locked(42, 3, 1) == dsm);
    pagecache_invalidate(42, 3);
    assert(pc_find_locked(42, 3, 0) == pinned);
    assert(g_pc_count == 3);
    puts("PASS: restamped pinned and DSM pages remain findable");
}
'''

with tempfile.TemporaryDirectory(prefix="axon-pagecache-", dir="/tmp/opencode") as tmp:
    c = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
