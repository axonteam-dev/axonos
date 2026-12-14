#!/usr/bin/env python3
"""Host-check the real bootstrap alias page tables and fail-closed publish."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
elf = (root / "core/elf.c").read_text()
start = elf.index("#define BOOT_EXEC_STACK_BASE")
end = elf.index("static int kernel_execve_init_on_safe_stack", start)
implementation = elf[start:end]
program = r"""
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <paging.h>
#define MMIO_IDENTITY_LIMIT 0x100000000ULL
typedef struct { uint64_t *pml4; } mm_t;
static unsigned char arena[8 * (128 * 1024 + 4096)] __attribute__((aligned(4096)));
static size_t used, allocations, frees, fail_at;
static void *kmalloc(size_t n) {
    if (++allocations == fail_at) return NULL;
    void *p = arena + used; used += n; assert(used <= sizeof(arena)); return p;
}
static void kfree(void *p) { assert(p); frees++; }
""" + implementation + r"""
int main(void) {
    uint64_t root[512] = {0}, cloned[512];
    mm_t mm = {root};
    assert(boot_exec_slots == 0);
    assert(BOOT_EXEC_L4_INDEX == 258);
    fail_at = 3;
    assert(boot_exec_alias_prepare(&mm) < 0);
    assert(frees == 2 && !root[BOOT_EXEC_L4_INDEX]);
    for (size_t i = 0; i < BOOT_EXEC_STACK_SLOTS; i++) assert(!boot_exec_backing[i]);
    fail_at = 0; allocations = 0; frees = 0; used = 0; boot_exec_state = 0;
    root[BOOT_EXEC_L4_INDEX] = 0x123;
    assert(boot_exec_alias_prepare(&mm) < 0);
    assert(root[BOOT_EXEC_L4_INDEX] == 0x123);
    assert(frees == BOOT_EXEC_STACK_SLOTS);
    root[BOOT_EXEC_L4_INDEX] = 0;
    boot_exec_state = 0;
    used = 0;
    assert(boot_exec_alias_prepare(&mm) == 0);
    uint64_t flags = PG_PRESENT | PG_RW | PG_NX;
    assert(root[BOOT_EXEC_L4_INDEX] == ((uintptr_t)boot_exec_l3 | flags));
    assert(boot_exec_l3[0] == ((uintptr_t)boot_exec_l2 | flags));
    assert(boot_exec_l2[0] == ((uintptr_t)boot_exec_l1 | flags));
    for (size_t i = 0; i < 256; i++) {
        uintptr_t base = ((uintptr_t)boot_exec_backing[i / 32] + 4095) & ~(uintptr_t)4095;
        assert(boot_exec_l1[i] == ((base + (i % 32) * 4096) | flags));
    }
    for (size_t i = 256; i < 512; i++) assert(!boot_exec_l1[i]);
    memcpy(cloned, root, sizeof(root));
    cloned[0] = 0xdeadbeef;
    assert(cloned[BOOT_EXEC_L4_INDEX] == root[BOOT_EXEC_L4_INDEX]);
    assert(!(root[BOOT_EXEC_L4_INDEX] & PG_US));
    assert(boot_exec_alias_prepare(&mm) == 0);
    puts("PASS: supervisor alias layout, clone and collision rejection");
}
"""
with tempfile.TemporaryDirectory(prefix="axon-exec-alias-", dir="/tmp/opencode") as tmp:
    src, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-no-pie",
                    "-I", str(root / "inc"), str(src), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
