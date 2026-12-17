#!/usr/bin/env python3
"""Exercise the actual shared-anon VMA publication function with host stubs."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "mm/user_vma.c").read_text()
start = src.index("int user_vma_add_shared_anon(")
end = src.index("\nint user_vma_can_unmap_range(", start)
program = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#define USER_VMA_MAX 4
#define USER_VMA_MM_MAX 3
#define USER_VMA_KIND_SHM_ANON 5
typedef struct { int used; uint64_t tid; uintptr_t addr; size_t len;
                 int prot, kind; void *file; uint64_t file_off; } user_vma_t;
typedef struct { int unused; } mm_t;
typedef struct { mm_t *mm; } thread_t;
static user_vma_t global[USER_VMA_MAX], per_mm[USER_VMA_MM_MAX];
static user_vma_t *g_user_vmas = global;
static int g_user_vma_lock, have_storage = 1;
static mm_t mm;
static thread_t owner = { &mm };
static thread_t *thread_get(int tid) { return tid == 7 ? &owner : 0; }
static user_vma_t *user_vma_mm_storage(mm_t *m, int create) {
    (void)m; (void)create;
    return have_storage ? per_mm : 0;
}
static void acquire_irqsave(int *l, unsigned long *f) { (void)l; *f = 0; }
static void release_irqrestore(int *l, unsigned long f) { (void)l; (void)f; }
''' + src[start:end] + r'''
int main(void) {
    assert(user_vma_add_shared_anon(8, 0x8000000, 4096, 3) == -1);
    have_storage = 0;
    assert(user_vma_add_shared_anon(7, 0x8000000, 4096, 3) == -1);
    assert(!global[0].used && !per_mm[0].used);
    have_storage = 1;
    for (int i = 0; i < USER_VMA_MM_MAX; i++) per_mm[i].used = 1;
    assert(user_vma_add_shared_anon(7, 0x8000000, 4096, 3) == -1);
    assert(!global[0].used);
    per_mm[0].used = 0;
    for (int i = 0; i < USER_VMA_MAX; i++) global[i].used = 1;
    assert(user_vma_add_shared_anon(7, 0x8000000, 4096, 3) == -1);
    assert(!per_mm[0].used);
    global[0].used = 0;
    assert(user_vma_add_shared_anon(7, 0x8000000, 4096, 0) == 0);
    assert(global[0].used && global[0].tid == 7 && global[0].prot == 0);
    assert(per_mm[0].used && per_mm[0].tid == 0 && per_mm[0].prot == 0);
    assert(global[0].addr == per_mm[0].addr && global[0].len == per_mm[0].len);
    assert(global[0].kind == USER_VMA_KIND_SHM_ANON &&
           per_mm[0].kind == USER_VMA_KIND_SHM_ANON);
}
'''
with tempfile.TemporaryDirectory(prefix="shared-vma-", dir="/tmp/opencode") as tmp:
    source, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    source.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: shared-anon VMA publication is all-or-nothing on capacity failures")
