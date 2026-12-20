#!/usr/bin/env python3
"""Exercise preservation and relocation of Linux boot_params/initrd."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
stub = (root / "boot/kzip_stub.c").read_text()


def function(signature):
    if signature not in stub:
        raise ValueError(f"function signature not found: {signature}")
    start = stub.rindex(signature)
    opening = stub.index("{", start)
    end, depth = opening + 1, 1
    while depth:
        depth += (stub[end] == "{") - (stub[end] == "}")
        end += 1
    return stub[start:end]


program = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <bootmem.h>
#include <bootparam.h>

static uint8_t linux_boot_params_copy[LINUX_BOOTPARAM_MIN_SIZE]
        __attribute__((aligned(4096)));
static char linux_cmdline_copy[2048] __attribute__((aligned(16)));
static struct bootmem linux_boot_map;
static uint8_t input_params[4096] __attribute__((aligned(4096)));
static const char input_cmdline[] = "axon.init=systemd root=/dev/sda1";
extern const uint8_t _end[];
static void boot_line(const char *s) { (void)s; }
static void boot_hex32(uint32_t v) { (void)v; }
static void panic_msg(const char *s) { fprintf(stderr, "%s\n", s); abort(); }
''' + "\n".join(function(sig) for sig in (
    "static void *memcpy_local(void *dst, const void *src, size_t n) {",
    "static void *memmove_local(void *dst, const void *src, size_t n) {",
    "static uint32_t rd32(const uint8_t *p) {",
    "static uint64_t rd64(const uint8_t *p) {",
    "static int looks_hsqs(const uint8_t *p, size_t n) {",
    "static int looks_cpio_newc(const uint8_t *p, size_t n) {",
    "static void wr32(uint8_t *p, uint32_t value)",
    "static void reserve_live_range(uint64_t start, uint64_t size)",
    "static uint64_t preserve_linux_bootparams(uint64_t phys)",
)) + r'''
int main(void) {
    const uint64_t initrd_phys = 0x30000000ULL;
    const size_t initrd_size = 4096;
    const size_t mapped_size = 0x03000000;
    uint8_t *initrd = mmap((void *)(uintptr_t)initrd_phys, mapped_size,
                           PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                           -1, 0);
    if (initrd == MAP_FAILED) {
        perror("test: map the initrd fixture without replacing existing memory");
        return 1;
    }
    memcpy(initrd, "hsqs Linux initrd fixture", 25);
    uint8_t *e = input_params + 0x2d0;
    input_params[0x1e8] = 1;
    uint32_t magic = LINUX_BOOTPARAM_HEADER_MAGIC;
    memcpy(input_params + LINUX_BOOTPARAM_OFF_HDR_MAGIC, &magic, sizeof(magic));
    uint64_t ram_base = 0x100000, ram_size = 0x32f00000ULL;
    memcpy(e, &ram_base, sizeof(ram_base));
    memcpy(e + 8, &ram_size, sizeof(ram_size));
    uint32_t usable = 1;
    memcpy(e + 16, &usable, sizeof(usable));
    uint32_t cmdline = (uint32_t)(uintptr_t)input_cmdline;
    uint32_t rd = (uint32_t)initrd_phys, rd_size = (uint32_t)initrd_size;
    memcpy(input_params + LINUX_BOOTPARAM_OFF_CMDLINE, &cmdline, sizeof(cmdline));
    memcpy(input_params + LINUX_BOOTPARAM_OFF_RAMDISK_IMG, &rd, sizeof(rd));
    memcpy(input_params + LINUX_BOOTPARAM_OFF_RAMDISK_SZ, &rd_size, sizeof(rd_size));

    uint64_t saved = preserve_linux_bootparams((uint64_t)(uintptr_t)input_params);
    assert(saved == (uint64_t)(uintptr_t)linux_boot_params_copy);
    assert(memcmp((void *)(uintptr_t)saved, input_params, sizeof(input_params)) != 0);
    const uint8_t *params = (const uint8_t *)(uintptr_t)saved;
    uint32_t saved_cmd, saved_rd;
    memcpy(&saved_cmd, params + LINUX_BOOTPARAM_OFF_CMDLINE, sizeof(saved_cmd));
    memcpy(&saved_rd, params + LINUX_BOOTPARAM_OFF_RAMDISK_IMG, sizeof(saved_rd));
    assert(saved_cmd == (uint32_t)(uintptr_t)linux_cmdline_copy);
    assert(strcmp((const char *)(uintptr_t)saved_cmd, input_cmdline) == 0);
    assert(saved_rd != (uint32_t)initrd_phys);
    assert(memcmp((const void *)(uintptr_t)saved_rd, initrd, initrd_size) == 0);
    assert(memcmp(input_params + LINUX_BOOTPARAM_OFF_RAMDISK_IMG, &rd, sizeof(rd)) == 0);
    assert(munmap(initrd, mapped_size) == 0);
    puts("PASS: Linux boot_params and command line preserved; initrd relocated before payload load");
    return 0;
}
'''

assert ".multiboot2" not in (root / "boot/linux_stub.asm").read_text()
assert "mov dword [linux_boot_params_saved], esi" in (root / "boot/linux_stub.asm").read_text()
with tempfile.TemporaryDirectory(prefix="axon-boot-info-") as tmp:
    source = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    source.write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-fno-pie", "-no-pie", "-Wl,-Ttext-segment=0x08000000",
                    "-I", str(root / "inc"), str(source),
                    str(root / "mem/bootmem.c"), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
