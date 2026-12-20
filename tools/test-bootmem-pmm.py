#!/usr/bin/env python3
"""Host-only Linux E820 and disjoint PMM regressions."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]

program = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/mman.h>
#include <bootmem.h>
#include <pmm.h>
#include <spinlock.h>

#define P 4096ULL
#define M (1024ULL * 1024ULL)
#define LIMIT (4ULL * 1024ULL * M)
#define HIGH 0x61000000ULL
#define LOW_END 0x5f500000ULL

void acquire_irqsave(spinlock_t *l, unsigned long *f) { (void)l; *f = 0; }
void release_irqrestore(spinlock_t *l, unsigned long f) { (void)l; (void)f; }
void kprintf(const char *fmt, ...) { (void)fmt; }

struct fixture { uint8_t params[4096]; unsigned count; };
static void w32(uint8_t *p, uint32_t n) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(n >> (i * 8));
}
static void w64(uint8_t *p, uint64_t n) {
    w32(p, (uint32_t)n); w32(p + 4, (uint32_t)(n >> 32));
}
static void e820(struct fixture *f, uint64_t base, uint64_t len, uint32_t type) {
    uint8_t *e = f->params + 0x2d0 + 20 * f->count++;
    w64(e, base); w64(e + 8, len); w32(e + 16, type);
    f->params[0x1e8] = (uint8_t)f->count;
}

static void e820_tests(void) {
    struct fixture f = {0};
    struct bootmem map;
    e820(&f, 256 * M, 6 * M, 2);
    e820(&f, M, 1023 * M, 1);
    e820(&f, 900 * M, 300 * M, 1);
    assert(bootmem_from_linux_e820(&map, f.params, sizeof(f.params), LIMIT) == 0);
    assert(bootmem_is_free(&map, 100 * M, 200 * M));
    assert(!bootmem_is_free(&map, 256 * M, 257 * M));
    assert(bootmem_is_free(&map, 1024 * M, 1100 * M));
    assert(bootmem_free_bytes(&map, 256 * M - P, 262 * M + P) == 2 * P);
    assert(bootmem_from_linux_e820(&map, f.params, 4095, LIMIT) != 0);
    f.params[0x1e8] = 129;
    assert(bootmem_from_linux_e820(&map, f.params, sizeof(f.params), LIMIT) != 0);
    f.params[0x1e8] = 3;
    w64(f.params + 0x250, 1);
    assert(bootmem_from_linux_e820(&map, f.params, sizeof(f.params), LIMIT) != 0);
    w64(f.params + 0x250, 0);
    w64(f.params + 0x2d0 + 40, UINT64_MAX - 1);
    w64(f.params + 0x2d0 + 48, 4);
    assert(bootmem_from_linux_e820(&map, f.params, sizeof(f.params), LIMIT) != 0);
    f.params[0x1e8] = 0;
    assert(bootmem_from_linux_e820(&map, f.params, sizeof(f.params), LIMIT) != 0);
}

static void heap_tests(void) {
    struct fixture f = {0};
    struct bootmem map;
    uint64_t lo, hi;
    e820(&f, M, 3071 * M, 1);
    assert(bootmem_from_linux_e820(&map, f.params, sizeof(f.params), LIMIT) == 0);
    assert(bootmem_find_heap(&map, HIGH, 64 * M, LOW_END, HIGH, &lo, &hi) == 0);
    assert(lo == HIGH && hi == 3072 * M);
    size_t heap = bootmem_heap_size(lo, (size_t)(hi - lo), HIGH, 1024 * M);
    assert(heap >= 128 * M && heap <= 1024 * M);
    assert(bootmem_reserve(&map, lo, lo + heap) == 0);
    assert(bootmem_free_bytes(&map, HIGH, LIMIT) > 256 * M);
    assert(bootmem_find_topdown(&map, 64 * M, 2 * M, 256 * M, LIMIT,
                                16 * M, &lo) == 0);
    assert((lo & (2 * M - 1)) == 0);

    struct fixture low = {0};
    e820(&low, M, 1023 * M, 1);
    assert(bootmem_from_linux_e820(&map, low.params, sizeof(low.params), LIMIT) == 0);
    assert(bootmem_find_heap(&map, 64 * M, 64 * M, LOW_END, HIGH, &lo, &hi) == 0);
    assert(lo == 64 * M && hi == 1024 * M);
}

static void pmm_tests(void) {
    const size_t pages = 64, size = pages * P;
    uint8_t *mem = mmap(NULL, size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    assert(mem != MAP_FAILED && (uintptr_t)mem + size < LIMIT);
    uintptr_t base = (uintptr_t)mem;
    memset(mem, 0xa5, size);
    struct fixture f = {0};
    struct bootmem map;
    e820(&f, base, size, 1);
    e820(&f, base + 15 * P + 1, 2 * P - 2, 2);
    assert(bootmem_from_linux_e820(&map, f.params, sizeof(f.params), LIMIT) == 0);
    assert(bootmem_reserve(&map, base, base + P) == 0);
    assert(bootmem_reserve(&map, base + 40 * P, base + 41 * P) == 0);
    size_t count = 0;
    int expected[64];
    void *got[64];
    for (size_t i = 0; i < pages; i++) {
        expected[i] = bootmem_is_free(&map, base + i * P, base + (i + 1) * P);
        count += (size_t)expected[i];
    }
    assert(!expected[0] && !expected[15] && !expected[16]);
    assert(!expected[40]);
    pmm_init(0, 0);
    for (size_t i = 0; i < map.count; i++)
        assert(pmm_add_range(map.ranges[i].start, map.ranges[i].end) == 0);
    assert(pmm_ready() && pmm_total_pages() == count && pmm_free_pages() == count);
    assert(pmm_add_range(map.ranges[0].start, map.ranges[0].end) != 0);
    uint8_t before = mem[15 * P];
    pmm_free_page(mem + 15 * P);
    pmm_free_page(mem + P + 1);
    assert(mem[15 * P] == before && pmm_free_pages() == count);
    for (size_t i = 0; i < count; i++) {
        got[i] = pmm_alloc_page(); assert(got[i]);
        size_t index = ((uintptr_t)got[i] - base) / P;
        assert(index < pages && expected[index]); expected[index] = 0;
    }
    assert(!pmm_alloc_page() && pmm_free_pages() == 0);
    for (size_t i = 0; i < count; i++) pmm_free_page(got[i]);
    assert(pmm_free_pages() == count);
    assert(munmap(mem, size) == 0);
}

int main(void) {
    e820_tests(); heap_tests(); pmm_tests();
    puts("PASS: Linux E820 parsing, boot memory allocation and disjoint PMM ranges");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="axon-bootmem-") as tmp:
    source = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    source.write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "inc"), str(source),
                    str(root / "mem/bootmem.c"), str(root / "mem/pmm.c"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
