#!/usr/bin/env python3
"""Verify bounded AML S5 parsing with literal Zero/One and integer opcodes."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "cpu/etc/acpi_powerbtn.c").read_text()
start = src.index("static int acpi_s5_integer(")
end = src.index("\nstatic void acpi_scan_definition_block(", start)
program = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
static struct { uint8_t slp_typa, slp_typb; int have_s5; } g_hw;
static void klogprintf(const char *format, ...) { (void)format; }
''' + src[start:end] + r'''
int main(void) {
    const uint8_t zeros[] = {0x08,0x5c,'_','S','5','_',0x12,0x06,0x04,0,0,0,0};
    acpi_try_parse_s5_from_aml(zeros, sizeof(zeros));
    assert(g_hw.have_s5 && g_hw.slp_typa == 0 && g_hw.slp_typb == 0);
    memset(&g_hw, 0, sizeof(g_hw));
    const uint8_t bytes[] = {0x08,'_','S','5','_',0x12,0x08,0x04,0x0a,5,0x0a,5,0,0};
    acpi_try_parse_s5_from_aml(bytes, sizeof(bytes));
    assert(g_hw.have_s5 && g_hw.slp_typa == 5 && g_hw.slp_typb == 5);
    memset(&g_hw, 0, sizeof(g_hw));
    const uint8_t invalid[] = {0x08,'_','S','5','_',0x12,0x06,0x02,0x0a,11,0,0,
                               0x0a,5,0x0a,5};
    acpi_try_parse_s5_from_aml(invalid, sizeof(invalid));
    assert(!g_hw.have_s5);
    const uint8_t truncated[] = {0x08,'_','S','5','_',0x12,0x3f,0x02,0x0a,5};
    acpi_try_parse_s5_from_aml(truncated, sizeof(truncated));
    assert(!g_hw.have_s5);
    const uint8_t unrelated[] = {0x5c,'_','S','5','_',0x12,0x06,0x02,0,0,0,0};
    acpi_try_parse_s5_from_aml(unrelated, sizeof(unrelated));
    assert(!g_hw.have_s5);
    const uint8_t extended[] = {0x08,'_','S','5','_',0x12,0x47,0x00,0x02,0x01,0,0,0};
    acpi_try_parse_s5_from_aml(extended, sizeof(extended));
    assert(g_hw.have_s5 && g_hw.slp_typa == 1 && g_hw.slp_typb == 0);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-acpi-s5-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: ACPI S5 package parser handles constants and rejects malformed AML")
