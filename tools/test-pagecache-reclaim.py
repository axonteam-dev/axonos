#!/usr/bin/env python3
"""Exercise the actual page cache: bounded reclaim, pinned pages and invalidation."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "mm/pagecache.c").read_text()
source = "\n".join(line for line in source.splitlines() if not line.startswith("#include"))
prefix = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#define PAGE_SIZE_4K 4096
typedef struct { int held; } spinlock_t;
typedef struct { unsigned long linux_tgid; } thread_t;
struct fs_file { uint64_t backing_id, backing_gen; size_t size; const char *path; };
typedef struct { int prior; } mm_dm_ctx_t;
static int in_dm, reads;
static unsigned refs = 1, refchecks, releases;
static thread_t *thread_current(void) { return NULL; }
static void klogprintf_logonly(const char *fmt, ...) { (void)fmt; }
static void acquire_irqsave(spinlock_t *l, unsigned long *f) {
    assert(!l->held); l->held = 1; *f = 0;
}
static void release_irqrestore(spinlock_t *l, unsigned long f) {
    (void)f; assert(l->held); l->held = 0;
}
static void *kmalloc(size_t n) { void *p = malloc(n); assert(p); return p; }
static void kfree(void *p) { free(p); }
static unsigned frame_refcount(uint64_t pa) { (void)pa; refchecks++; return refs; }
static void frame_release(uint64_t pa) { (void)pa; releases++; }
static int frame_retain(uint64_t pa) { (void)pa; return 0; }
static void *frame_alloc_zero(void) { return calloc(1, PAGE_SIZE_4K); }
static mm_dm_ctx_t mm_enter_direct_map(void) {
    mm_dm_ctx_t c = {in_dm}; in_dm = 1; return c;
}
static void mm_leave_direct_map(mm_dm_ctx_t c) { in_dm = c.prior; }
static uint64_t fs_current_generation(struct fs_file *f) { return f->backing_gen; }
static ssize_t fs_read(struct fs_file *f, void *b, size_t n, size_t off) {
    assert(in_dm); (void)f; reads++;
    memset(b, (int)(off / PAGE_SIZE_4K + 7), n); return (ssize_t)n;
}
'''
tests = r'''
static struct pagecache_ent *add(uint64_t page) {
    struct pagecache_ent *e = calloc(1, sizeof(*e)); assert(e);
    e->backing_id = 1; e->generation = 1; e->page_index = page;
    e->pa = (page + 1) * PAGE_SIZE_4K;
    unsigned b = pc_hash(1, 1, page);
    e->next = g_pc_bucket[b]; g_pc_bucket[b] = e;
    pc_clock_add_locked(e); g_pc_count++;
    return e;
}
static void clear(void) {
    refs = 1; g_pc_inv_left = 0;
    pagecache_invalidate(1, 0);
    assert(!g_pc_count && !g_pc_clock && !g_pc_lock.held);
}
int main(void) {
    /* No pinned frame can be freed. Repeated failed reclaim must advance,
     * not restart a 32768-page scan on every miss. */
    struct pagecache_ent *entries[32768];
    for (unsigned i = 0; i < 32768; i++) entries[i] = add(i);
    refs = 2; refchecks = releases = 0;
    for (unsigned i = 0; i < 1024; i++) {
        unsigned before = refchecks;
        assert(pc_evict_one_locked() == -1);
        assert(refchecks - before <= PAGECACHE_RECLAIM_SCAN);
    }
    assert(!releases && g_pc_count == 32768);
    for (unsigned i = 0; i < 32768; i++) assert(!entries[i]->referenced);
    printf("pinned: 1024 failed reclaim calls, %u frame checks (not 33554432)\n", refchecks);
    refs = 1;
    assert(pc_evict_one_locked() == 0 && releases == 1 && g_pc_count == 32767);
    clear();
    /* Second chance, clock-hand removal and last-node removal. */
    struct pagecache_ent *a = add(10), *b = add(20), *c = add(30);
    assert(pc_evict_one_locked() == -1 && g_pc_count == 3);
    a->referenced = 1;
    assert(pc_evict_one_locked() == 0 && !pc_find_locked(1, 1, 20));
    assert(pc_find_locked(1, 1, 10) == a && pc_find_locked(1, 1, 30) == c);
    (void)b;
    clear();
    /* DSM and mapped entries survive invalidation, including generation
     * changes. Deletion of another node must leave the hand valid. */
    a = add(40); a->dsm = 1; add(50); g_pc_inv_left = 0;
    pagecache_invalidate(1, 2);
    assert(g_pc_count == 1 && g_pc_clock == a && a->generation == 2);
    assert(pc_evict_one_locked() == -1);
    a->dsm = 0; refs = 2;
    pagecache_invalidate(1, 3);
    assert(g_pc_count == 1 && a->generation == 3);
    clear();
    /* Actual get hit sets the reference bit and returns the same physical
     * page, rather than inventing a private copy for a shared mapping. */
    struct fs_file file = {1, 1, PAGE_SIZE_4K, "/library.so"};
    uint64_t first, second;
    assert(pagecache_get(&file, 0, &first) == 0 && reads == 1 && !in_dm);
    a = pc_find_locked(1, 1, 0); assert(a && a->pa == first);
    a->referenced = 0;
    assert(pagecache_get(&file, 0, &second) == 0 && second == first && reads == 1);
    assert(a->referenced == 1 && !in_dm);
    clear(); free((void *)(uintptr_t)first);
    puts("PASS: bounded CLOCK reclaim, shared/pinned retention, hits and invalidation");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-reclaim-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(prefix + source + tests)
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
