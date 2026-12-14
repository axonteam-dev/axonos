#!/usr/bin/env python3
"""Test the actual initrd parking selector against holes and live objects."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "boot/kzip_stub.c").read_text()
start = source.index("static int kzip_find_initfs_park(")
helper = source[start:source.index("\n}\n", start) + 3]
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <bootmem.h>
#define M (1024ULL * 1024ULL)
static void w32(uint8_t *p, uint32_t n) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(n >> (8 * i));
}
static void w64(uint8_t *p, uint64_t n) {
    w32(p, (uint32_t)n); w32(p + 4, (uint32_t)(n >> 32));
}
''' + helper + r'''
int main(void) {
    uint8_t mb[256] = {0};
    uint64_t park = 0;
    /* Type 1 RAM up to 2 GiB, with a reserved hole near its top. */
    w32(mb + 8, 6); w32(mb + 12, 64); w32(mb + 16, 24);
    w64(mb + 24, M); w64(mb + 32, 2047 * M); w32(mb + 40, 1);
    w64(mb + 48, 1900 * M); w64(mb + 56, 100 * M); w32(mb + 64, 2);
    /* First module is the initrd being moved. */
    w32(mb + 72, 3); w32(mb + 76, 24);
    w32(mb + 80, 300 * M); w32(mb + 84, 364 * M);
    /* Another loader module must not be overwritten. */
    w32(mb + 96, 3); w32(mb + 100, 24);
    w32(mb + 104, 1800 * M); w32(mb + 108, 1850 * M);
    /* Framebuffer takes another high area. */
    w32(mb + 120, 8); w32(mb + 124, 32);
    w64(mb + 128, 1700 * M); w32(mb + 136, 1024 * 1024);
    w32(mb + 144, 32);
    w32(mb + 152, 0); w32(mb + 156, 8); w32(mb, 160);
    assert(kzip_find_initfs_park(mb, 72, 64 * M, 140 * M, &park) == 0);
    assert(park >= 256 * M && (park % (2 * M)) == 0);
    assert(park + 64 * M <= 1800 * M);
    assert(park >= 1732 * M || park + 64 * M <= 1700 * M);
    assert(kzip_find_initfs_park(mb, 72, 64 * M, 128 * M - 1, &park) != 0);
    assert(kzip_find_initfs_park(mb, 72, 1900 * M, 140 * M, &park) != 0);
    w32(mb + 16, 23); /* malformed memory map */
    assert(kzip_find_initfs_park(mb, 72, 64 * M, 140 * M, &park) != 0);
}
'''
with tempfile.TemporaryDirectory(prefix="axon-kzip-") as tmp:
    src, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-I", str(root / "inc"),
                    str(root / "mem/bootmem.c"), str(src), "-o", str(exe)],
                   check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: initrd parking avoids RAM holes, framebuffer and other modules")
