#!/usr/bin/env python3
"""VMA lookup must not substitute stale per-thread mirrors for mm holes."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "mm/user_vma.c").read_text()


def section(start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


program = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
typedef struct fs_file { int refs; } fs_file;
typedef struct user_vma {
    int used, prot, kind; uint64_t tid, file_off; uintptr_t addr; size_t len;
    fs_file *file;
} user_vma_t;
#define USER_VMA_MAX 16
#define USER_VMA_MM_MAX 8
typedef struct { user_vma_t *vmas; } mm_t;
typedef struct { int tid, ring; mm_t *mm; } thread_t;
typedef struct { int locked; } spinlock_t;
static user_vma_t g_user_vmas[USER_VMA_MAX], mm_vmas[USER_VMA_MM_MAX];
static spinlock_t g_user_vma_lock;
static mm_t mm = {mm_vmas};
static thread_t task = {1, 3, &mm};
static void acquire_irqsave(spinlock_t *l, unsigned long *flags) {
    assert(!l->locked); l->locked = 1; *flags = 0;
}
static void release_irqrestore(spinlock_t *l, unsigned long flags) {
    (void)flags; assert(l->locked); l->locked = 0;
}
static thread_t *thread_get(int tid) { return tid == 1 ? &task : NULL; }
static user_vma_t *user_vma_mm_storage(mm_t *m, int create) {
    (void)create; return m ? m->vmas : NULL;
}
static void fs_file_get(fs_file *f) { f->refs++; }
''' + section("static int user_vma_is_better_containing(",
              "static int user_vma_add_nolock(") + section(
    "static int user_vma_tid_matches_runner_mm_nolock(",
    "static int user_vma_split_runner_at_nolock(") + section(
    "int user_vma_lookup_after(", "int user_vma_grow(") + r'''
int main(void) {
    uintptr_t start, end;
    g_user_vmas[0] = (user_vma_t){.used=1, .tid=1, .addr=0x10000, .len=0x4000};
    mm_vmas[0] = (user_vma_t){.used=1, .tid=1, .addr=0x20000, .len=0x1000};
    assert(user_vma_lookup_after(&task, 0x11000, &start, &end, NULL, NULL, NULL, NULL) == 0);
    assert(start == 0x20000 && end == 0x21000);
    assert(user_vma_lookup_after(&task, 0x21000, &start, &end, NULL, NULL, NULL, NULL) == -1);
    assert(user_vma_lookup_after(&task, 0x20010, &start, &end, NULL, NULL, NULL, NULL) == 0);
    assert(start == 0x20000);
    puts("PASS: lookup respects authoritative per-mm VMAs");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-vma-lookup-") as tmp:
    c, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", str(c), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
