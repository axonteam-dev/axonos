#!/usr/bin/env python3
"""Identity permission repair must not change unrelated 4 KiB mappings."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "mm/user_map.c").read_text()
start = source.index("int user_map_mark_identity_2m(")
end = source.index("\n}", start) + 2
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define PAGE_SIZE_2M 0x200000ULL
#define PAGE_SIZE_4K 0x1000ULL
#define PG_PRESENT 1ULL
#define PG_RW 2ULL
#define PG_US 4ULL
#define PG_PS_2M 0x80ULL
#define PG_SOFT_COW 0x200ULL
#define PG_NX (1ULL << 63)
#define PG_ADDR_MASK 0x000ffffffffff000ULL
typedef struct { uint64_t *pml4; } mm_t;
typedef struct { mm_t *mm; } thread_t;
static uint64_t l4[512] __attribute__((aligned(4096)));
static uint64_t l3[512] __attribute__((aligned(4096)));
static uint64_t l2[512] __attribute__((aligned(4096)));
static uint64_t l1[512] __attribute__((aligned(4096)));
static thread_t *thread_get_current_user(void) { return 0; }
static thread_t *thread_current(void) { return 0; }
static mm_t *mm_kernel(void) { return 0; }
static uint64_t paging_read_cr3(void) { return (uintptr_t)l4; }
static uintptr_t heap_base_addr(void) { return 0; }
static uintptr_t heap_region_end_exclusive(void) { return 0; }
static void invlpg(void *p) { (void)p; }
''' + source[start:end] + r'''
int main(void) {
    l4[0] = (uintptr_t)l3 | PG_PRESENT | PG_RW;
    l3[0] = (uintptr_t)l2 | PG_PRESENT | PG_RW;
    l2[2] = (uintptr_t)l1 | PG_PRESENT | PG_RW;
    l1[1] = 0x401000 | PG_PRESENT;
    l1[2] = 0x402000 | PG_PRESENT | PG_US | PG_NX;
    uint64_t before = l1[2];
    assert(user_map_mark_identity_2m(0x401000, 0x402000) == 0);
    assert((l1[1] & (PG_US | PG_RW)) == (PG_US | PG_RW));
    assert(l1[2] == before);
    puts("PASS: identity repair preserves adjacent PTE");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-identity-prot-", dir="/tmp/opencode") as tmp:
    c = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(c), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
