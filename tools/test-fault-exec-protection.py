#!/usr/bin/env python3
"""Present NX faults must not be repaired for non-executable VMAs."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "cpu/ints/idt.c").read_text()
start = source.index("static int fault_try_user_identity_us(")
end = source.index("static int fault_try_fix_ldso_kernel_phdr(", start)
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define MMIO_IDENTITY_LIMIT 0x100000000ULL
#define PAGE_SIZE_2M 0x200000ULL
typedef struct { uint64_t *pml4; } mm_t;
typedef struct { int ring, tid; mm_t *mm, *mm_ptemplate; } thread_t;
static uint64_t pml4[512], kpml4[512];
static mm_t mm = {pml4}, kernel = {kpml4};
static thread_t t = {3, 10, &mm, 0};
static int prot = 3, repaired;
static thread_t *thread_current(void) { return &t; }
static thread_t *thread_get_current_user(void) { return &t; }
static mm_t *mm_kernel(void) { return &kernel; }
static int user_vma_covers_page(int tid, uintptr_t a) { (void)tid;(void)a; return 1; }
static int user_vma_covers_page_mm(mm_t *m, uintptr_t a) { (void)m;(void)a; return 1; }
static int user_vma_lookup_after(thread_t *x, uintptr_t a, uintptr_t *lo, uintptr_t *hi,
                                 int *k, int *p, void *f, void *o) {
    (void)x;(void)k;(void)f;(void)o; *lo = a & ~0xfffULL; *hi = *lo + 4096; *p = prot; return 0;
}
static int fault_try_mmap_lazy_anon(uint64_t a) { (void)a; repaired++; return 1; }
static int user_vma_is_lazy_file_page_for(thread_t *x, uintptr_t a) { (void)x;(void)a; return 0; }
static int mm_privatize_identity_range(mm_t *m, uint64_t a, uint64_t b) {
    (void)m;(void)a;(void)b; return 0;
}
static int user_map_mark_identity_2m(uint64_t a, uint64_t b) { (void)a;(void)b; return 0; }
''' + source[start:end] + r'''
int main(void) {
    assert(fault_try_user_identity_us(0xe019000, 0x15) == 0);
    assert(repaired == 0);
    prot = 5;
    assert(fault_try_user_identity_us(0xe019000, 0x15) == 1);
    assert(repaired == 1);
    puts("PASS: non-executable VMA rejects present instruction fault");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-exec-fault-") as tmp:
    c, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", str(c), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
