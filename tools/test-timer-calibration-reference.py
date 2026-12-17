#!/usr/bin/env python3
"""Host-side checks of the timer calibration code, with simulated PIT/TSC."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
klog = (root / "core/klog.c").read_text()
start = klog.index("void klog_calibrate_tsc(void)")
end = klog.index("\nvoid klog_reanchor_tsc", start)
calibrate = klog[start:end].replace('asm volatile("pause" ::: "memory");', "(void)0;")

apic = (root / "cpu/timer/apic_timer.c").read_text()
start = apic.index("static const uint8_t apic_dividers[]")
end = apic.index("\n/* Last programmed period", start)
dividers = apic[start:end]
start = apic.index("static uint8_t find_best_divider(")
end = apic.index("\nstatic uint32_t divider_val_for_reg", start)
find_divider = apic[start:end]

program = r"""
#include <assert.h>
#include <stdint.h>
static uint64_t klog_tsc_hz, klog_tsc_per_us, klog_tsc_base, klog_time_base_usec;
static uint32_t pit_frequency = 250;
static uint64_t ticks, fake_tsc;
static int stopped;
static uint64_t pit_get_ticks(void) { return stopped ? ticks : ticks++; }
static uint64_t klog_rdtsc(void) { uint64_t v = fake_tsc; fake_tsc += 104000000; return v; }
static uint64_t sysinfo_tsc_hz_hint(void) { return 0; }
#define kprintf(...) ((void)0)
""" + calibrate + "\n" + dividers + "\n" + find_divider + r"""
int main(void) {
    /* 26 simulated PIT ticks over 104 million cycles at 250 Hz. */
    klog_calibrate_tsc();
    assert(klog_tsc_hz == 1000000000ull && klog_tsc_per_us == 1000);

    /* A stopped IRQ0 must not leave a stale calibration published. */
    stopped = 1;
    klog_calibrate_tsc();
    assert(klog_tsc_hz == 0 && klog_tsc_per_us == 0);

    uint32_t count = 0;
    assert(find_best_divider(250, 100000000, &count) == 3 && count == 25000);
    /* Document the observed bad PIT reference: a 1.43 MHz base results in
       a 357-count period. This test does not assert that reference is valid. */
    assert(find_best_divider(250, 1430857, &count) == 3 && count == 357);
}
"""
with tempfile.TemporaryDirectory(prefix="axon-timer-cal-", dir="/tmp/opencode") as tmp:
    source, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    source.write_text(program)
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: TSC calibration and APIC divider with simulated references")
