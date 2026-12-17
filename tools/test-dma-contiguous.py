#!/usr/bin/env python3
"""Check DMA segment validation across virtual page boundaries."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <dma_contiguous.h>
static int fragmented, missing;
uint64_t virt_to_phys(uint64_t va) {
    if (missing && va >= 0x3000) return 0;
    if (fragmented && va >= 0x3000) return va + 0x200000;
    return va + 0x100000;
}
int main(void) {
    assert(!dma_contiguous_phys(NULL, 10));
    assert(!dma_contiguous_phys((void *)0x2100, 0));
    assert(!dma_contiguous_phys((void *)(uintptr_t)(UINT64_MAX - 10), 12));
    assert(dma_contiguous_phys((void *)0x2100, 0x2000) == 0x102100);
    fragmented = 1;
    assert(dma_contiguous_phys((void *)0x2100, 0xf00) == 0x102100);
    assert(!dma_contiguous_phys((void *)0x2100, 0xf01));
    fragmented = 0; missing = 1;
    assert(!dma_contiguous_phys((void *)0x2100, 0x2000));
    puts("PASS: contiguous DMA validation, fragmentation and overflow");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-dma-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    test = tmp / "test.c"
    test.write_text(program)
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "inc"), str(test), "-o", str(tmp / "test")],
                   check=True)
    subprocess.run([str(tmp / "test")], check=True)
