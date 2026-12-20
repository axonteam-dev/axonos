#!/usr/bin/env python3
"""Check Linux boot-protocol VGA gating and the disabled early console."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
asm = (root / "boot/linux_stub.asm").read_text()
assert ".multiboot2" not in asm
assert "mov dword [linux_boot_params_saved], esi" in asm
assert "cmp byte [esi + 0x0f], 0x70" in asm
assert "cmp dword [esi + 0x1c0], 0" in asm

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
with tempfile.TemporaryDirectory(prefix="axon-vga-") as tmp:
    d = Path(tmp)
    (d / "console.c").write_text(console)
    subprocess.run(["cc", "-std=c11", "-ffunction-sections", "-fdata-sections",
                    "-Wl,--gc-sections", "-I", str(root), "-I", str(root / "inc"),
                    str(d / "console.c"), "-o", str(d / "console")], check=True)
    subprocess.run([str(d / "console")], check=True)
print("PASS: Linux boot protocol VGA gating and disabled console")
