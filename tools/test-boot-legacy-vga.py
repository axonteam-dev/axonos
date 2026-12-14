#!/usr/bin/env python3
"""Exercise the actual early MB2 VGA classifier and disabled C console."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
asm = (root / "boot/multiboot.asm").read_text()
start = asm.index("mb2_legacy_vga_allowed:")
end = asm.index("section .rodata", start)
classifier = "bits 32\nsection .text\nglobal mb2_legacy_vga_allowed\n" + asm[start:end]
test = r"""
typedef unsigned u32;
static u32 mb[64] __attribute__((aligned(8)));
static int call(u32 magic, u32 *p) {
    u32 r;
    __asm__ volatile("call mb2_legacy_vga_allowed" : "=a"(r)
                     : "a"(magic), "b"(p) : "ecx", "edx", "memory");
    return r;
}
static void clear(void) {
    for (int i = 0; i < 64; i++) mb[i] = 0;
    mb[0] = 16; mb[3] = 8;
}
static int test(void) {
    clear(); if (call(0x36d76289, mb) != 1) return 1;
    if (call(0, mb) || call(0x36d76289, 0) ||
        call(0x36d76289, (u32 *)((char *)mb + 1))) return 2;
    for (u32 t = 11; t <= 20; t++) {
        if (t > 12 && t < 17) continue;
        clear(); mb[0] = 24; mb[2] = t; mb[3] = 8; mb[5] = 8;
        if (call(0x36d76289, mb)) return 3;
    }
    clear(); mb[0] = 24; mb[2] = 6; mb[3] = 8; mb[5] = 8;
    if (!call(0x36d76289, mb)) return 4;
    clear(); mb[3] = 7; if (call(0x36d76289, mb)) return 5;
    clear(); mb[0] = 24; mb[2] = 6; mb[3] = 0xffffffff;
    if (call(0x36d76289, mb)) return 6;
    clear(); mb[0] = 24; mb[2] = 6; mb[3] = 8;
    if (call(0x36d76289, mb)) return 7;
    clear(); mb[1] = 1; if (call(0x36d76289, mb)) return 8;
    clear(); mb[0] = 17; if (call(0x36d76289, mb)) return 9;
    clear(); mb[0] = 0x200008; if (call(0x36d76289, mb)) return 10;
    clear(); mb[0] = 24; mb[2] = 6; mb[3] = 9; mb[5] = 8;
    if (call(0x36d76289, mb)) return 11;
    return 0;
}
void _start(void) {
    int result = test();
    __asm__ volatile("int $0x80" :: "a"(1), "b"(result));
    __builtin_unreachable();
}
"""
console = r"""
#include <stdint.h>
#include "boot/kzip_stub.c"
uint32_t legacy_vga_enabled;
int main(void) {
    legacy_vga_enabled = 0;
    boot_line((const char *)(uintptr_t)1);
    return 0;
}
"""
with tempfile.TemporaryDirectory(prefix="axon-vga-", dir="/tmp/opencode") as tmp:
    d = Path(tmp)
    (d / "classifier.asm").write_text(classifier)
    (d / "test.c").write_text(test)
    (d / "console.c").write_text(console)
    subprocess.run(["nasm", "-f", "elf32", str(d / "classifier.asm"),
                    "-o", str(d / "classifier.o")], check=True)
    subprocess.run(["cc", "-m32", "-ffreestanding", "-fno-pie", "-fno-stack-protector",
                    "-nostdlib", "-no-pie", "-Wl,-z,noexecstack",
                    str(d / "test.c"), str(d / "classifier.o"),
                    "-o", str(d / "test")], check=True)
    subprocess.run([str(d / "test")], check=True)
    subprocess.run(["cc", "-std=c11", "-ffunction-sections", "-fdata-sections",
                    "-Wl,--gc-sections", "-I", str(root), "-I", str(root / "inc"),
                    str(d / "console.c"), "-o", str(d / "console")], check=True)
    subprocess.run([str(d / "console")], check=True)
print("PASS: MB2 VGA classifier and disabled console")
