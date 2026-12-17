#!/usr/bin/env python3
"""Exercise the actual PIT delay routine with deterministic fake clocks."""
from pathlib import Path
import subprocess
import tempfile

source = Path(__file__).with_name("pit.c").read_text()
start = source.index("void pit_sleep_ms(")
end = source.index("// Get current tick count", start)
routine = source[start:end].replace('asm volatile("pause" ::: "memory");', "advance();")
program = r"""
#include <assert.h>
#include <stdint.h>
#include <limits.h>
static volatile uint64_t timer_ticks;
static volatile uint32_t timer_frequency, pit_frequency;
static uint64_t klog_tsc_per_us, now_us, tick_step, us_step;
static unsigned advances;
static uint64_t time_monotonic_us(void) { return now_us; }
static void advance(void) {
    ++advances;
    timer_ticks += tick_step;
    now_us += us_step;
}
""" + routine + r"""
int main(void) {
    pit_frequency = 250;
    timer_frequency = 250;
    tick_step = 1;
    pit_sleep_ms(0);
    assert(advances == 0);
    pit_sleep_ms(1);
    assert(advances == 2);
    advances = 0;
    pit_sleep_ms(2);
    assert(advances == 2);
    advances = 0;
    timer_frequency = 1000; /* LAPIC rate differs from PIT */
    pit_sleep_ms(10);
    assert(advances == 11);
    advances = 0;
    timer_ticks = UINT64_MAX;
    pit_sleep_ms(1);
    assert(advances == 2);
    advances = 0;
    timer_frequency = 250;
    tick_step = 1000000000;
    pit_sleep_ms(UINT32_MAX); /* multiplication must not wrap at 32 bits */
    assert(advances == 2);
    advances = 0;
    klog_tsc_per_us = 1;
    now_us = 0;
    us_step = 100;
    pit_sleep_ms(1);
    assert(advances == 10 && now_us == 1000);
    return 0;
}
"""
with tempfile.TemporaryDirectory(prefix="axon-pit-", dir="/tmp/opencode") as tmp:
    path = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    path.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(path), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: PIT delay with clocksource, tick fallback, wrap and large delays")
