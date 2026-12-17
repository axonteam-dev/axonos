#!/usr/bin/env python3
"""Verify AP timer programming does not inherit the BSP's running status."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "cpu/timer/apic_timer.c").read_text()
start = source.index("int apic_timer_start_secondary(")
end = source.index("\n}\n", start) + 3
smp = (root / "cpu/smp/smp.c").read_text()
entry = smp[smp.index("void smp_ap_entry(void) {"):]
assert "int local_timer_programmed = apic_timer_start_secondary((int)cpu) == 0;" in entry
assert entry.index("if (!local_timer_programmed)") < entry.index("__atomic_or_fetch(&smp_online_mask")
assert entry.index('asm volatile("sti"') < entry.index("smp_wait_for_local_timer(")
assert entry.index("smp_wait_for_local_timer(") < entry.index("__atomic_or_fetch(&smp_online_mask")
handler = source[source.index("void apic_timer_handler("):
                 source.index("\nvoid apic_timer_init(", source.index("void apic_timer_handler("))]
assert handler.index("!(smp_online_cpus()") < handler.index("thread_account_timer_tick(")

program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#define SMP_MAX_CPUS 4
#define APIC_TIMER_VECTOR 44
#define APIC_TIMER_TSC_DEADLINE 2
#define APIC_TIMER_PERIODIC 0
#define MSR_IA32_TSC_DEADLINE 0x6e0
#define LAPIC_TIMER_DIV_REG 0x3e0
#define LAPIC_TIMER_INIT_REG 0x380
static struct { bool running; } apic_timer_state;
static int g_tsc_deadline_mode;
static uint64_t g_tsc_deadline_interval, g_tsc_deadline_next_pc[SMP_MAX_CPUS];
static uint32_t g_timer_init_count, g_timer_div_reg;
static unsigned lvt_calls, msr_calls, register_calls;
static uint64_t last_deadline;
static uint64_t apic_rdtsc(void) { return 100; }
static void apic_set_lvt_timer(int vector, int mode, bool masked) {
    (void)vector; (void)mode; (void)masked; lvt_calls++;
}
static void apic_wrmsr(unsigned reg, uint64_t value) {
    (void)reg; last_deadline = value; msr_calls++;
}
static void apic_write(unsigned reg, uint32_t value) {
    (void)reg; (void)value; register_calls++;
}
''' + source[start:end] + r'''
int main(void) {
    assert(apic_timer_start_secondary(1) == -1);
    apic_timer_state.running = true;
    assert(apic_timer_start_secondary(0) == -1);
    assert(apic_timer_start_secondary(SMP_MAX_CPUS) == -1);
    assert(apic_timer_start_secondary(1) == -1); /* BSP running, no AP setup */
    assert(lvt_calls == 0 && register_calls == 0 && msr_calls == 0);
    g_timer_init_count = 1000;
    assert(apic_timer_start_secondary(1) == 0);
    assert(lvt_calls == 1 && register_calls == 2 && msr_calls == 0);
    g_tsc_deadline_mode = 1;
    assert(apic_timer_start_secondary(1) == -1); /* no periodic fallback */
    assert(lvt_calls == 1 && register_calls == 2 && msr_calls == 0);
    g_tsc_deadline_interval = 250;
    assert(apic_timer_start_secondary(1) == 0);
    assert(g_tsc_deadline_next_pc[1] == 350 && last_deadline == 350);
    assert(lvt_calls == 2 && register_calls == 2 && msr_calls == 1);
}
'''

with tempfile.TemporaryDirectory(prefix="axon-ap-timer-", dir="/tmp/opencode") as tmp:
    directory = Path(tmp)
    test = directory / "test.c"
    executable = directory / "test"
    test.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(test), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
    start = smp.index("static int smp_wait_for_local_timer(")
    end = smp.index("\n}\n", start) + 3
    wait = smp[start:end].replace("100000000ull", "20ull").replace(
        'asm volatile("pause" ::: "memory");', "advance();")
    test.write_text(r'''
#include <assert.h>
#include <stdint.h>
static uint64_t now, tick, step, tick_after, spins;
static uint64_t pit_get_time_ms(void) { return now; }
static uint64_t apic_timer_ticks_for_cpu(int cpu) { (void)cpu; return tick; }
static void advance(void) {
    spins++;
    now += step;
    if (tick_after && spins >= tick_after) tick++;
}
''' + wait + r'''
int main(void) {
    step = 100; tick_after = 4;
    assert(smp_wait_for_local_timer(1, 0) == 1 && spins == 4);
    now = tick = spins = 0; step = 100; tick_after = 0;
    assert(smp_wait_for_local_timer(1, 0) == 0 && spins == 10);
    now = tick = spins = 0; step = 0;
    assert(smp_wait_for_local_timer(1, 0) == 0 && spins == 20);
}
''')
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(test), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
print("PASS: AP online gate requires a programmed local timer")
