#!/usr/bin/env python3
"""A failed VMA registration must remove pages installed by mmap."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "mm/user_mmap.c").read_text()
start = source.index("    if (file_lazy) {", source.index("/* Non-FIXED: address"))
end = source.index("    uint64_t sum_next", start)
block = source[start:end]
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
typedef struct { int unused; } thread_t;
struct fs_file { const char *path; };
#define USER_MM_ENOSPC 28
static int unmaps;
static int user_vma_add_file(uint64_t t, uintptr_t a, size_t n, int p, int k,
                             struct fs_file *f, uint64_t off) {
    (void)t;(void)a;(void)n;(void)p;(void)k;(void)f;(void)off; return -1;
}
static int user_vma_add_shared_anon(uint64_t t, uintptr_t a, size_t n, int p) {
    (void)t;(void)a;(void)n;(void)p; return -1;
}
static int user_vma_add(uint64_t t, uintptr_t a, size_t n, int p, int k) {
    (void)t;(void)a;(void)n;(void)p;(void)k; return -1;
}
static int user_mmap_unmap_pages(thread_t *t, uintptr_t a, size_t n) {
    (void)t; assert(a == 0x3000 && n == 4096); unmaps++; return 0;
}
static uint64_t user_mm_ret_err(int e) { return (uint64_t)-(int64_t)e; }
static int mm_va_leaf_pa(void *m, uintptr_t a, uint64_t *p) {
    (void)m;(void)a;(void)p; return 0;
}
''' .replace("typedef struct { int unused; } thread_t;",
              "typedef struct { void *mm; } thread_t;") + r'''
static uint64_t check(int which) {
    struct fs_file file = { "test" };
    thread_t task = { 0 }, *tcur = &task;
    uintptr_t addr = 0x3000;
    size_t len = 4096;
    uint64_t vtid = 1, file_lazy_off = 0, eager_file_off = 0;
    int file_lazy = which == 0, shared_anon = which == 2, prot = 3, mmap_vma_kind = 1;
    struct fs_file *file_lazy_f = &file, *eager_file = which == 1 ? &file : NULL;
''' + block + r'''
    return 0;
}
int main(void) {
    for (int i = 0; i < 4; i++) {
        unmaps = 0;
        assert(check(i) == user_mm_ret_err(USER_MM_ENOSPC));
        assert(unmaps == 1);
    }
    puts("PASS: failed mmap registration unmaps installed pages");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-mmap-cleanup-") as tmp:
    c, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-variable", str(c), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
