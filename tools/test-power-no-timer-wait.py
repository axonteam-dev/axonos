#!/usr/bin/env python3
"""Power request consumption must not wait on timer ticks from an IRQ."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "core/power.c").read_text()
start = src.index("typedef enum {")
body = src[start:]
assert "apic_timer_sleep_ms" not in body
program = r'''
#include <assert.h>
static int shutdowns, reboots;
static void klogprintf(const char *format, ...) { (void)format; }
static void acpi_try_power_off(void) { shutdowns++; }
static void reboot_system(void) { reboots++; }
''' + body + r'''
int main(void) {
    power_poll(); assert(!shutdowns && !reboots);
    power_request_shutdown("test"); assert(power_is_pending());
    power_poll(); assert(shutdowns == 1 && !power_is_pending());
    power_poll(); assert(shutdowns == 1);
    power_request_reboot("test"); power_poll(); assert(reboots == 1);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-power-poll-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: pending power actions do not wait for timer ticks")
