#!/usr/bin/env python3
"""VMA insertion must not report success when the mm index is full."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "mm/user_vma.c").read_text()


def section(start, end):
    a = source.index(start)
    return source[a:source.index(end, a)]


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
#define USER_VMA_MAX 4
#define USER_VMA_MM_MAX 2
#define USER_VMA_KIND_MMAP 2
#define USER_VMA_KIND_MMAP_LAZY 3
#define USER_VMA_KIND_ELF_LOAD 4
#define USER_VMA_KIND_SHM 5
typedef struct { user_vma_t *vmas; } mm_t;
typedef struct { int tid; mm_t *mm; } thread_t;
typedef struct { int locked; } spinlock_t;
static user_vma_t global[USER_VMA_MAX], *g_user_vmas = global;
static user_vma_t mm_vmas[USER_VMA_MM_MAX];
static spinlock_t g_user_vma_lock;
static mm_t mm = {mm_vmas};
static thread_t task = {1, &mm};
static void acquire_irqsave(spinlock_t *l, unsigned long *f) {
    assert(!l->locked); l->locked = 1; *f = 0;
}
static void release_irqrestore(spinlock_t *l, unsigned long f) {
    (void)f; assert(l->locked); l->locked = 0;
}
static thread_t *thread_get(int tid) { return tid == 1 ? &task : NULL; }
static user_vma_t *user_vma_mm_storage(mm_t *m, int create) {
    (void)create; return m ? m->vmas : NULL;
}
static void fs_file_get(fs_file *f) { f->refs++; }
static void user_vma_drop_file_nolock(user_vma_t *v) {
    if (v->file) v->file->refs--;
    v->file = NULL;
}
''' + section("int user_vma_add_mm(", "int user_vma_is_shared_page_mm(") + section(
    "static int user_vma_add_nolock(", "static int user_vma_split_at_nolock(") + section(
    "int user_vma_add(uint64_t", "/* Commit both indexes together:") + section(
    "int user_vma_add_file(", "/*\n * Linux filemap_fault for MAP_SHARED") + r'''
int main(void) {
    fs_file f = {0};
    mm_vmas[0].used = 1; mm_vmas[0].addr = 0x1000; mm_vmas[0].len = 0x1000;
    mm_vmas[1].used = 1; mm_vmas[1].addr = 0x2000; mm_vmas[1].len = 0x1000;
    assert(user_vma_add_file(1, 0x3000, 0x1000, 5, USER_VMA_KIND_MMAP_LAZY, &f, 0) != 0);
    for (int i = 0; i < USER_VMA_MAX; i++) assert(!global[i].used);
    assert(f.refs == 0);
    assert(user_vma_add(1, 0x3000, 0x1000, 3, USER_VMA_KIND_MMAP) != 0);
    for (int i = 0; i < USER_VMA_MAX; i++) assert(!global[i].used);
    mm_vmas[1].used = 0;
    assert(user_vma_add_file(1, 0x3000, 0x1000, 5, USER_VMA_KIND_MMAP_LAZY, &f, 0x4000) == 0);
    assert(f.refs == 2 && global[0].file == &f && mm_vmas[1].file == &f);
    assert(global[0].file_off == 0x4000 && mm_vmas[1].file_off == 0x4000);
    assert(user_vma_add_file(1, 0x3000, 0x1000, 1, USER_VMA_KIND_MMAP_LAZY, &f, 0x5000) == 0);
    assert(f.refs == 2 && global[0].prot == 1 && mm_vmas[1].prot == 1);
    assert(global[0].file_off == 0x5000 && mm_vmas[1].file_off == 0x5000);
    global[1].used = global[2].used = global[3].used = 1;
    mm_vmas[0].used = 0;
    assert(user_vma_add(1, 0x9000, 0x1000, 3, USER_VMA_KIND_MMAP) != 0);
    assert(!mm_vmas[0].used);
    puts("PASS: failed insertions leave both VMA indexes unchanged");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-vma-capacity-") as tmp:
    c, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                    str(c), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
