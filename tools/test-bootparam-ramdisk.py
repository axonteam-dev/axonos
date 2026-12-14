#!/usr/bin/env python3
"""Exercise the real Linux boot_params initrd parser with malformed ranges."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <bootparam.h>
static void put32(unsigned char *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i));
}
int main(void) {
    unsigned char raw[4097] = {0};
    unsigned char *p = raw + 1; /* Linux's packed data need not be aligned */
    uintptr_t start = 0x55;
    size_t size = 0x66;
    assert(linux_bootparams_ramdisk(p, &start, &size) == -2);
    assert(start == 0x55 && size == 0x66);
    put32(p + LINUX_BOOTPARAM_OFF_HDR_MAGIC, LINUX_BOOTPARAM_HEADER_MAGIC);
    assert(linux_bootparams_ramdisk(p, &start, &size) == -3);
    put32(p + LINUX_BOOTPARAM_OFF_RAMDISK_IMG, 0x12345000);
    put32(p + LINUX_BOOTPARAM_OFF_RAMDISK_SZ, 0x1000);
    assert(linux_bootparams_ramdisk(p, &start, &size) == 0);
    assert(start == 0x12345000 && size == 0x1000);
#if __SIZEOF_POINTER__ == 8
    put32(p + LINUX_BOOTPARAM_OFF_EXT_RD_IMG, 1);
    assert(linux_bootparams_ramdisk(p, &start, &size) == 0);
    assert(start == 0x112345000ULL && size == 0x1000);
    put32(p + LINUX_BOOTPARAM_OFF_EXT_RD_IMG, UINT32_MAX);
    put32(p + LINUX_BOOTPARAM_OFF_RAMDISK_IMG, 0xfffffff0);
    put32(p + LINUX_BOOTPARAM_OFF_RAMDISK_SZ, 0x1000);
    start = 0x55; size = 0x66;
    assert(linux_bootparams_ramdisk(p, &start, &size) == -4);
    assert(start == 0x55 && size == 0x66);
#endif
    assert(linux_bootparams_ramdisk(NULL, &start, &size) == -1);
    assert(linux_bootparams_ramdisk(p, NULL, &size) == -1);
    assert(linux_bootparams_ramdisk(p, &start, NULL) == -1);
}
'''
with tempfile.TemporaryDirectory(prefix="axon-bootparam-") as tmp:
    src, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-I", str(root / "inc"),
                    str(root / "core/entry/bootparam.c"), str(src), "-o", str(exe)],
                   check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: packed initrd fields and range overflow checks")
