#include <pit.h>
#include <apic_timer.h>
#include <klog.h>
#include <debug.h> 
#include <pic.h>
#include <idt.h>
#include <serial.h>
#include <vga.h>
#include <thread.h>
#include <vbe.h>
#include <cirrusfb.h>
#include <smp.h>
#include <loadavg.h>
#include <power.h>
#include <syscall.h>
#include <process.h>

// Global variables
volatile uint64_t pit_ticks = 0;
volatile uint32_t pit_frequency = 250;
volatile int pit_enabled = 0;
/* Common tick source used by scheduler/userspace timeouts (monotonic). */
volatile uint64_t timer_ticks = 0;
volatile uint32_t timer_frequency = 250;

// PIT handler - called on IRQ 0
void pit_handler(cpu_registers_t* regs) {
        pit_ticks++;
        timer_ticks++;

        /* Before thread_init(), PIT is only an early clock source. */
        if (!init) return;
        thread_account_timer_tick(regs && ((regs->cs & 3) == 3));
        if (regs) thread_sample_irq_rip(regs->rip, (regs->cs & 3) == 3);
        process_itimer_tick(pit_get_time_ms());
        if (smp_sched_cpu_id() == 0)
                syscall_net_l2_irq_poll();
        /* Publish now, but force this IRQ to return to the parent before any
         * later timer tick is allowed to select the new child. */
        int published_fork_child = 0;
        if (regs && ((regs->cs & 3) == 3))
                published_fork_child = syscall_publish_deferred_fork_child();

        /* Ensure ACPI/power requests progress even when system is otherwise idle at a prompt. */
        if (power_is_pending() && (!regs || ((regs->cs & 3) == 0))) {
                power_poll();
        }

        if (init && smp_sched_cpu_id() == 0) {
                static uint64_t loadavg_last_ms;
                uint64_t now_ms = pit_get_time_ms();
                if (now_ms - loadavg_last_ms >= 1000ull) {
                        loadavg_last_ms = now_ms;
                        loadavg_second_tick();
                }
        }

        thread_wake_expired_timeouts();
        /* Cursor and deferred framebuffer damage must progress in ring 3 too. */
        if (cirrusfb_is_ready()) {
                cirrusfb_update_cursor();
        } else if (vbe_is_available()) {
                vbefb_update_cursor();
        } else {
                vga_update_cursor();
        }
        {
                uint32_t resched_quantum = pit_frequency / 100u;
                if (resched_quantum < 1u)
                        resched_quantum = 1u;
                if ((pit_ticks % resched_quantum) == 0)
                        thread_request_resched();
        }
        /* Userspace is BSP-only even when APs exist; preempt ring-3 on cpu0. */
        if (regs && ((regs->cs & 3) == 3)) {
                if (smp_sched_cpu_id() == 0) {
                        /* Match LAPIC: ~100 Hz forced preemption (~10 ms).
                         * After wake_up_new_task on this tick, preempt immediately. */
                        if (published_fork_child) {
                                thread_ring3_preempt_if_waiters();
                        } else {
                                uint32_t quantum = pit_frequency / 100u;
                                if (quantum < 1u)
                                        quantum = 1u;
                                if ((pit_ticks % quantum) == 0)
                                        thread_ring3_preempt_if_waiters();
                        }
                }
                return;
        }
        
/* SMP: never thread_schedule() from IRQ — nested scheduler + sched_lock corrupts state.
   Idle loops + IPI wake other CPUs; BSP is driven by syscalls/yield.

   Ring-0 must not be preempted from IRQ either: filesystem write paths (ramfs
   write/ftruncate) hold node/block spinlocks with plain acquire() (IF stays 1)
   so that a large memset or kmalloc inside the critical section doesn't starve
   IRQs.  If the PIT handler switches away from such a holder, a peer spinning
   acquire_irqsave() on the same lock disables IF, preventing the timer IRQ
   from ever rescheduling the holder — the system wedges permanently (the tmux
   + vim :w hard freeze).  Scheduler entry stays at ring-3 preemption, syscall
   return, thread_block and thread_yield. */
        (void)0;
}

// Initialize PIT with default frequency (100 Hz)
void pit_init() {
        
        /* Linux-like HZ=250: enough scheduler resolution without IRQ livelock
           on virtualized hardware. */
        int freq = 250;
        pit_enabled = 1;
        pit_set_frequency(freq);
        // Set up PIT handler for IRQ 0
        idt_set_handler(32, pit_handler); // IRQ 0 = vector 32
}

// Disable PIT - stop timer interrupts
void pit_disable(void) {
    pit_enabled = 0;
    // Stop PIT by setting channel 0 to mode 0 (interrupt on terminal count)
    // with maximum divisor (0 = 65536) which effectively stops the timer
    outb(PIT_COMMAND, PIT_CMD_CHANNEL0 | PIT_CMD_ACCESS_BOTH | PIT_CMD_MODE0 | PIT_CMD_BINARY);
    outb(PIT_CHANNEL0, 0);   // Low byte = 0
    outb(PIT_CHANNEL0, 0);   // High byte = 0
    
    kprintf("PIT: Disabled\n");
}

// Set PIT frequency in Hz
void pit_set_frequency(uint32_t frequency) {
        if (frequency == 0) return;
        
        // Calculate divisor
        uint32_t divisor = PIT_FREQUENCY / frequency;
        
        // Ensure divisor is in valid range (1-65535)
        if (divisor < 1) divisor = 1;
        if (divisor > 65535) divisor = 65535;
        
        // Recalculate actual frequency
        pit_frequency = PIT_FREQUENCY / divisor;
        timer_frequency = pit_frequency;
        
        // Set the divisor
        pit_set_divisor((uint16_t)divisor);
}

// Set PIT divisor directly
void pit_set_divisor(uint16_t divisor) {
        // Send command byte
        // Use MODE2 (rate generator) to have linear down-counting, which simplifies
        // reading the current counter value for time interpolation
        outb(PIT_COMMAND, PIT_CMD_CHANNEL0 | PIT_CMD_ACCESS_BOTH | PIT_CMD_MODE2 | PIT_CMD_BINARY);
        
        // Send divisor (low byte first, then high byte)
        outb(PIT_CHANNEL0, divisor & 0xFF);
        outb(PIT_CHANNEL0, (divisor >> 8) & 0xFF);
}

// Get current PIT count
uint16_t pit_get_current_count() {
        // Latch current count (counter latch command: channel0 + access=00)
        outb(PIT_COMMAND, PIT_CMD_CHANNEL0);
        // Read latched count (low then high)
        uint16_t lo = inb(PIT_CHANNEL0);
        uint16_t hi = inb(PIT_CHANNEL0);
        return (uint16_t)((hi << 8) | lo);
}

// Sleep for specified number of milliseconds
void pit_sleep_ms(uint32_t milliseconds) {
        if (!milliseconds)
                return;

        /* Prefer the calibrated clocksource: sub-tick waits are common during
         * controller reset, and rounding them down to zero skips the wait. */
        int use_clocksource = klog_tsc_per_us != 0;
        uint64_t start_us = use_clocksource ? time_monotonic_us() : 0;
        uint64_t delay_us = (uint64_t)milliseconds * 1000ull;
        uint64_t start_ticks = timer_ticks;
        uint64_t freq = timer_frequency ? timer_frequency : pit_frequency;
        /* Without a clocksource the first tick may be imminent. Wait one extra
         * tick to guarantee at least the requested interval, even at HZ=250. */
        uint64_t delay_ticks = ((uint64_t)milliseconds * freq + 999ull) / 1000ull + 1ull;
        /* A broken clock must not hang bring-up forever. */
        uint64_t spins = 0;
        uint64_t spin_limit = (uint64_t)milliseconds * 50000000ull + 500000000ull;
        while (use_clocksource
                   ? time_monotonic_us() - start_us < delay_us
                   : timer_ticks - start_ticks < delay_ticks) {
                if (++spins > spin_limit)
                        break;
                asm volatile("pause" ::: "memory");
        }
}

// Get current tick count
uint64_t pit_get_ticks() {
        return pit_ticks;
}

// Get time in milliseconds since boot
uint64_t pit_get_time_ms() {
        return pit_get_time_us() / 1000ull;
}

/* Tick-resolution microseconds (no TSC). Prefer time_monotonic_us() for apps. */
uint64_t pit_get_time_us(void) {
        /* Linux-style clocksource/clockevent split: once calibrated, TSC owns
         * wall time; PIT/LAPIC ticks only drive scheduling and wakeups. */
        if (klog_tsc_per_us)
                return time_monotonic_us();
        uint64_t freq = timer_frequency;
        if (freq == 0)
                return 0;
        return (timer_ticks * 1000000ull) / freq;
}

uint64_t pit_get_frequency() {
        return timer_frequency ? timer_frequency : pit_frequency;
}

int pit_is_enabled(void) {
        return pit_enabled;
}
