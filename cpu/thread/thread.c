#include <thread.h>
#include <heap.h>
#include <klog.h>
#include <debug.h>
#include <string.h>
#include <pit.h>
#include <mmio.h>
#include <vga.h>
#include <context.h>
#include <devfs.h>
#include <gdt.h>
#include <mm.h>
#include <paging.h>
#include <power.h>
#include <exec.h>
#include <spinlock.h>
#include <smp.h>
#include <fs.h>
#include <stdio.h>
#include <syscall.h>
#include <process.h>
#include <fpu.h>

#define MAX_THREADS 512
thread_t* threads[MAX_THREADS];
int thread_count = 0;
static thread_t *volatile current_cpu[SMP_MAX_CPUS];
static spinlock_t sched_lock = { 0 };
static uint32_t sched_fifo_counter;
/* Set by thread_wake_expired_timeouts() (runs every timer tick): the global
 * timeout scan is already done, so the next thread_schedule may skip it. */
static int g_timeouts_scanned;
/*
 * The active ring-3 task is CPU-local.  Keeping one global pointer lets a
 * sibling CPU's fork/vfork child replace the caller seen by wait4(), signal
 * delivery, and exec helpers.  In particular BusyBox init then observes
 * ECHILD even though kill(child, 0) succeeds.
 */
static thread_t* current_user[SMP_MAX_CPUS] = { NULL };
static thread_t* idle_thread_by_cpu[SMP_MAX_CPUS];
static volatile uint8_t need_resched[SMP_MAX_CPUS];
/* Raw timer-tick CPU accounting (converted to USER_HZ in /proc). */
static uint64_t cpu_user_ticks;
static uint64_t cpu_nice_ticks;
static uint64_t cpu_system_ticks;
static uint64_t cpu_idle_ticks;
/* Per-CPU raw ticks for /proc/stat cpuN lines. */
static uint64_t cpu_user_ticks_pc[SMP_MAX_CPUS];
static uint64_t cpu_nice_ticks_pc[SMP_MAX_CPUS];
static uint64_t cpu_system_ticks_pc[SMP_MAX_CPUS];
static uint64_t cpu_idle_ticks_pc[SMP_MAX_CPUS];
int init = 0;
static int init_user_tid = -1;

static void thread_note_ready_nolock(thread_t *t);
static int thread_is_any_idle(const thread_t *t);

static inline int thread_time_after_eq32(uint32_t now, uint32_t deadline) {
        return (int32_t)(now - deadline) >= 0;
}

static uint32_t thread_deadline_ms(uint32_t delay_ms) {
        uint32_t now = (uint32_t)pit_get_time_ms();
        if (delay_ms == 0) delay_ms = 1;
        if (delay_ms > 0x7FFFFFFFu) delay_ms = 0x7FFFFFFFu;
        uint32_t deadline = now + delay_ms;
        /* Zero means no timeout in the wakeup scans.  A wrapped deadline
         * must not turn a timed sleep into an indefinite one. */
        return deadline ? deadline : 1;
}

void thread_wake_expired_timeouts(void) {
        uint32_t now = (uint32_t)pit_get_time_ms();
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        for (int i = 0; i < thread_count; ++i) {
                thread_t *t = threads[i];
                if (!t || t->sleep_until == 0)
                        continue;
                if ((t->state == THREAD_SLEEPING || t->state == THREAD_BLOCKED) &&
                    thread_time_after_eq32(now, t->sleep_until)) {
                        t->sleep_until = 0;
                        thread_note_ready_nolock(t);
                }
        }
        /* The scan is global (touches the whole table), so the very next
         * thread_schedule on any CPU may skip repeating it. */
        g_timeouts_scanned = 1;
        release_irqrestore(&sched_lock, irqf);
}

/* forward declaration */
thread_t* thread_get(int pid);
thread_t* thread_current(void);

static int thread_is_any_idle(const thread_t *t) {
        if (!t)
                return 0;
        for (int i = 0; i < SMP_MAX_CPUS; i++) {
                if (idle_thread_by_cpu[i] == t)
                        return 1;
        }
        return 0;
}

void thread_sample_irq_rip(uint64_t rip, int user_mode) {
        thread_t *cur = thread_current();
        if (!cur || cur->ring != 3) return;
        if (user_mode) cur->last_irq_user_rip = rip;
        else cur->last_irq_kernel_rip = rip;
}

void thread_account_timer_tick(int user_mode) {
        int cpu = smp_sched_cpu_id();
        if (cpu < 0 || cpu >= SMP_MAX_CPUS)
                cpu = 0;

        thread_t *cur = thread_current();
        if (!cur || thread_is_any_idle(cur)) {
                __atomic_fetch_add(&cpu_idle_ticks_pc[cpu], 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&cpu_idle_ticks, 1, __ATOMIC_RELAXED);
        } else if (cur->ring == 3 && user_mode) {
                cur->utime_ticks++;
                if (cur->nice > 0) {
                        __atomic_fetch_add(&cpu_nice_ticks_pc[cpu], 1, __ATOMIC_RELAXED);
                        __atomic_fetch_add(&cpu_nice_ticks, 1, __ATOMIC_RELAXED);
                } else {
                        __atomic_fetch_add(&cpu_user_ticks_pc[cpu], 1, __ATOMIC_RELAXED);
                        __atomic_fetch_add(&cpu_user_ticks, 1, __ATOMIC_RELAXED);
                }
        } else {
                cur->stime_ticks++;
                __atomic_fetch_add(&cpu_system_ticks_pc[cpu], 1, __ATOMIC_RELAXED);
                __atomic_fetch_add(&cpu_system_ticks, 1, __ATOMIC_RELAXED);
        }

        /*
         * Periodic timer currently fires on BSP only. Topology still reports
         * N CPUs, and htop scales process CPU% by N / delta(total jiffies).
         * Charge silent CPUs as idle so totals grow at ncpus*HZ.
         */
        if (cpu == 0) {
                int n = smp_cpu_count();
                for (int i = 1; i < n && i < SMP_MAX_CPUS; i++) {
                        if (smp_online_cpus() & (1u << i))
                                continue;
                        __atomic_fetch_add(&cpu_idle_ticks_pc[i], 1, __ATOMIC_RELAXED);
                        __atomic_fetch_add(&cpu_idle_ticks, 1, __ATOMIC_RELAXED);
                }
        }
}

static void thread_ticks_to_user_hz(uint64_t raw, uint64_t *out) {
        if (!out)
                return;
        uint32_t freq = (uint32_t)pit_get_frequency();
        if (freq == 0)
                freq = 1000u;
        *out = (raw * 100ull) / (uint64_t)freq;
}

void thread_cpu_times_user_hz(uint64_t *user, uint64_t *nice, uint64_t *system,
                              uint64_t *idle) {
        thread_ticks_to_user_hz(__atomic_load_n(&cpu_user_ticks, __ATOMIC_RELAXED), user);
        thread_ticks_to_user_hz(__atomic_load_n(&cpu_nice_ticks, __ATOMIC_RELAXED), nice);
        thread_ticks_to_user_hz(__atomic_load_n(&cpu_system_ticks, __ATOMIC_RELAXED), system);
        thread_ticks_to_user_hz(__atomic_load_n(&cpu_idle_ticks, __ATOMIC_RELAXED), idle);
}

void thread_cpu_times_user_hz_cpu(int cpu, uint64_t *user, uint64_t *nice,
                                  uint64_t *system, uint64_t *idle) {
        if (cpu < 0 || cpu >= SMP_MAX_CPUS) {
                if (user) *user = 0;
                if (nice) *nice = 0;
                if (system) *system = 0;
                if (idle) *idle = 0;
                return;
        }
        thread_ticks_to_user_hz(__atomic_load_n(&cpu_user_ticks_pc[cpu], __ATOMIC_RELAXED), user);
        thread_ticks_to_user_hz(__atomic_load_n(&cpu_nice_ticks_pc[cpu], __ATOMIC_RELAXED), nice);
        thread_ticks_to_user_hz(__atomic_load_n(&cpu_system_ticks_pc[cpu], __ATOMIC_RELAXED), system);
        thread_ticks_to_user_hz(__atomic_load_n(&cpu_idle_ticks_pc[cpu], __ATOMIC_RELAXED), idle);
}

/* declared below (needs main_thread, sched_lock, KERNEL_STACK_SIZE, thread_is_any_idle) */
int thread_reap(int pid);

int thread_runnable_nonidle_count(void) {
        int n = 0;
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        for (int i = 0; i < thread_count; ++i) {
                thread_t *t = threads[i];
                if (!t || thread_is_any_idle(t))
                        continue;
                if (t->state == THREAD_READY || t->state == THREAD_RUNNING)
                        n++;
        }
        release_irqrestore(&sched_lock, irqf);
        return n;
}

/* Call only under sched_lock. A task running on another CPU is not a
 * competitor for this CPU, and a pinned task cannot be scheduled here. */
static int thread_ready_on_cpu_nolock(const thread_t *t, int cpu) {
        if (!t || t->state != THREAD_READY || t->vfork_waiting ||
            thread_is_any_idle(t))
                return 0;
        if (t->bound_cpu >= 0 && t->bound_cpu != cpu)
                return 0;
        if (t->ring == 3 && t->sched_cpu_mask && !(t->sched_cpu_mask & (1u << cpu)))
                return 0;
        /* A wake can mark a blocking task READY before its CPU has actually
         * switched away. Never run the same task and kernel stack on another
         * CPU during that window. sched_lock protects current_cpu[]. */
        for (int i = 0; i < SMP_MAX_CPUS; i++) {
                if (i != cpu && current_cpu[i] == t)
                        return 0;
        }
#if !defined(AXON_EXPERIMENTAL_SMP) || !AXON_EXPERIMENTAL_SMP
        if (t->ring == 3 && cpu != 0)
                return 0;
#endif
        return 1;
}

void thread_set_cpu_mask(thread_t *t, uint32_t mask) {
        unsigned long flags;
        acquire_irqsave(&sched_lock, &flags);
        t->sched_cpu_mask = mask;
        int cpu = smp_sched_cpu_id();
        int migrate = !(mask & (1u << cpu));
        if (migrate && t->bound_cpu == cpu)
                t->bound_cpu = -1;
        release_irqrestore(&sched_lock, flags);
        if (migrate)
                thread_yield();
}

/* The task's state may already be TERMINATED while it is still executing its
 * exit path. Its object and both kernel stacks remain live until that CPU
 * has switched away under sched_lock. */
static int thread_on_any_cpu_nolock(const thread_t *t) {
        if (!t)
                return 0;
        for (int i = 0; i < SMP_MAX_CPUS; i++) {
                if (current_cpu[i] == t)
                        return 1;
        }
        return 0;
}

int thread_has_ready_on_cpu(int cpu) {
        int ready = 0;
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        for (int i = 0; i < thread_count; i++) {
                if (thread_ready_on_cpu_nolock(threads[i], cpu)) {
                        ready = 1;
                        break;
                }
        }
        release_irqrestore(&sched_lock, irqf);
        return ready;
}

thread_t *thread_idle_for_cpu(int cpu) {
        if (cpu < 0 || cpu >= SMP_MAX_CPUS)
                return NULL;
        return idle_thread_by_cpu[cpu];
}

static uint64_t thread_vruntime_delta(const thread_t *t) {
        int nice = t ? t->nice : 0;
        if (nice < -20) nice = -20;
        if (nice > 19) nice = 19;
        /* Lower nice grows more slowly and therefore receives a larger share.
         * Every runnable task still advances and remains eligible. */
        return (uint64_t)(nice + 21);
}

static inline void sched_set_current(thread_t *t) {
        current_cpu[smp_sched_cpu_id()] = t;
}

static void thread_account_block_nolock(thread_t *t) {
        /* prev_saved charges RUNNING outgoing tasks, but blocking changes the
         * state before that callback. Charge here while ownership is known.
         * Otherwise short-sleep poll/RX workers keep their old low vruntime
         * and can indefinitely outrank READY fork children when their timeout
         * expires during the scheduling scan. External/idempotent blocks must
         * not charge a task that isn't executing. */
        if (t && t == thread_current() && t->state == THREAD_RUNNING &&
            !thread_is_any_idle(t))
                t->sched_vruntime += thread_vruntime_delta(t);
}

static void thread_note_ready_nolock(thread_t *t) {
        if (!t)
                return;
        if (t->state == THREAD_READY)
                return;
        /* Never resurrect a killed/exited thread (SIGKILL from another task). */
        if (t->state == THREAD_TERMINATED)
                return;
        /*
         * Linux wait_for_vfork_done: parent stays unscheduled until
         * complete_vfork_done(). If we READY a vfork parent early it can
         * re-bind its syscall kstack; the child then SYSCALL's onto that
         * stack, smashes the wait frame/TLS, and GPF's (seen at BusyBox
         * locale setup rip=0x4b9375 with garbage RAX).
         */
        if (t->vfork_waiting)
                return;
        /* A long-blocked task must not accumulate unlimited priority over the
         * tasks that ran while it slept. Place it at the runnable floor, but
         * never reduce its runtime (or adjust a RUNNING task being requeued). */
        if (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING) {
                uint64_t floor = UINT64_MAX;
                for (int i = 0; i < thread_count; ++i) {
                        thread_t *r = threads[i];
                        if (!r || r == t || thread_is_any_idle(r) ||
                            (r->state != THREAD_READY && r->state != THREAD_RUNNING) ||
                            r->vfork_waiting)
                                continue;
                        if (r->sched_vruntime < floor)
                                floor = r->sched_vruntime;
                }
                if (floor != UINT64_MAX && t->sched_vruntime < floor)
                        t->sched_vruntime = floor;
        }
        t->sched_fifo_seq = ++sched_fifo_counter;
        t->state = THREAD_READY;
}

/* Called from context_switch_with_prev after outgoing context is fully saved (SMP-safe).
 * Unlocks only — IF must stay 0 until asm restores next thread (avoid IRQ during switch tail). */
void thread_schedule_prev_saved(thread_t *t) {
        if (t && t->state == THREAD_RUNNING) {
                t->sched_vruntime += thread_vruntime_delta(t);
                if (t->vfork_waiting)
                        t->state = THREAD_BLOCKED;
                else
                        thread_note_ready_nolock(t);
        }
        if (t && t->state == THREAD_TERMINATED &&
            __atomic_load_n(&t->exit_in_progress, __ATOMIC_RELAXED)) {
                /* We are now on the incoming stack, still under sched_lock.
                 * Capture IDs before publishing: a waiter can reap process
                 * state as soon as it observes exit_in_progress become zero. */
                int waiter = t->waiter_tid;
                int parent = t->parent_tid;
                __atomic_store_n(&t->exit_in_progress, 0, __ATOMIC_RELEASE);
                for (int i = 0; i < thread_count; ++i) {
                        thread_t *w = threads[i];
                        if (!w || ((int)(w->tid ? w->tid : 1) != waiter &&
                                   (int)(w->tid ? w->tid : 1) != parent))
                                continue;
                        if (w->state == THREAD_BLOCKED || w->state == THREAD_SLEEPING) {
                                w->sleep_until = 0;
                                thread_note_ready_nolock(w);
                        }
                }
        }
        release(&sched_lock);
}

void thread_note_ready(thread_t *t) {
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        thread_note_ready_nolock(t);
        release_irqrestore(&sched_lock, irqf);
}

int thread_nice_set(int tid, int nice) {
        if (nice < -20)
                nice = -20;
        if (nice > 19)
                nice = 19;
        thread_t *t = (tid == 0) ? thread_current() : thread_get(tid);
        if (!t)
                return -1;
        t->nice = nice;
        return 0;
}

int thread_nice_get(int tid) {
        thread_t *t = (tid == 0) ? thread_current() : thread_get(tid);
        if (!t)
                return -1;
        return t->nice;
}

void thread_mark_init_user(thread_t* t) {
        if (!t) return;
        if (!t->process) {
                process_t *p = process_create_init();
                if (p)
                        process_attach_thread(p, t);
        }
        /*
         * openrc-init exits immediately unless getpid()==1. Our init thread
         * usually has tid>1 (kernel threads already occupy early slots), and
         * process_attach_thread unifies process->pid with leader tid — so force
         * Linux-style PID 1 for the marked init process.
         */
        if (t->process)
                process_claim_pid1(t->process);
        t->pgid = 1;
        t->sid = 1;
        if (init_user_tid < 0) {
                init_user_tid = (int)t->tid;
                return;
        }
        thread_t *it = thread_get(init_user_tid);
        if (!it || it->state == THREAD_TERMINATED) {
                init_user_tid = (int)t->tid;
        }
}
static thread_t main_thread;

static int thread_context_valid(thread_t *t) {
        if (!t) return 0;
        uintptr_t tp = (uintptr_t)t;
        if (tp < 0x1000 || tp + sizeof(thread_t) >= (uintptr_t)MMIO_IDENTITY_LIMIT) return 0;
        uintptr_t rsp = (uintptr_t)t->context.rsp;
        if (rsp < 0x1000 || rsp >= (uintptr_t)MMIO_IDENTITY_LIMIT - 16) return 0;
        return 1;
}

/* 8KiB was too small for syscall_do; 128KiB covers fork/clone COW walks on large AS. */
#define KERNEL_STACK_SIZE (128 * 1024)
#define SYSCALL_KSTACK_SIZE (128 * 1024)

static void thread_free_resources(thread_t *t) {
        futex_cancel_thread(t);
        if (!t) return;
        /* mm may have been released in SYS_exit, but be defensive */
        if (t->mm && t->mm != mm_kernel()) {
                mm_release(t->mm);
                t->mm = mm_kernel();
        }
        if (t->mm_ptemplate) {
                mm_release(t->mm_ptemplate);
                t->mm_ptemplate = NULL;
        }
        /* kernel_stack points to top; allocation was KERNEL_STACK_SIZE+16 */
        if (t->kernel_stack) {
                void *raw = (void *)(uintptr_t)(t->kernel_stack - (uint64_t)KERNEL_STACK_SIZE);
                kfree(raw);
                t->kernel_stack = 0;
        }
        if (t->syscall_kstack_raw) {
                kfree(t->syscall_kstack_raw);
                t->syscall_kstack_raw = NULL;
                t->syscall_kstack_top = 0;
        }
        if (t->syscall_frame_kbuf) {
                kfree(t->syscall_frame_kbuf);
                t->syscall_frame_kbuf = NULL;
        }
        fpu_thread_destroy(t);
        thread_proc_env_free(t);
        kfree(t);
}

/* Reap a terminated user/kernel thread: remove slot so fork can reuse it. */
int thread_reap(int pid) {
        thread_t *victim = NULL;
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        for (int i = 0; i < thread_count; ++i) {
                thread_t *t = threads[i];
                if (!t) continue;
                if ((int)t->tid != pid) continue;
                if (t->state != THREAD_TERMINATED) break;
                /* don't reap main or idle threads */
                if (t == &main_thread || thread_is_any_idle(t)) break;
                if (thread_on_any_cpu_nolock(t)) break;
                threads[i] = NULL;
                victim = t;
                break;
        }
        /* shrink high-water mark when top slots are empty */
        while (thread_count > 1 && threads[thread_count - 1] == NULL)
                thread_count--;
        release_irqrestore(&sched_lock, irqf);
        if (victim) {
                thread_free_resources(victim);
                return 0;
        }
        return -1;
}

/* NULL out ->process/linux_tgid on every thread still pointing at `p`. Called
 * by process_reap/reap_zombie/discard immediately before the process_t is
 * freed: without it, CLONE_THREAD peers and TERMINATED-not-yet-reaped slots
 * keep a dangling process pointer that scheduler autoreap (thread_zombie_
 * autoreap_ok) and thread_wait_parent_alive dereference → UAF (T25). */
void thread_detach_process(process_t *p) {
        if (!p)
                return;
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        for (int i = 0; i < thread_count; ++i) {
                thread_t *t = threads[i];
                if (!t || t->process != p)
                        continue;
                t->process = NULL;
                t->linux_tgid = 0;
        }
        release_irqrestore(&sched_lock, irqf);
}

/* True if a living waiter still owns this zombie (wait4 must reap it). */
int thread_wait_parent_alive(const thread_t *t) {
        if (!t)
                return 0;
        if (t->process && t->process->parent &&
            t->process->parent->state != PROCESS_ZOMBIE)
                return 1;
        if (t->waiter_tid >= 0) {
                thread_t *w = thread_get(t->waiter_tid);
                if (w && w->ring == 3 && w->state != THREAD_TERMINATED)
                        return 1;
        }
        if (t->parent_tid < 0)
                return 0;
        /*
         * thread_get() matches the slot tid only. Fork stores that, but some
         * paths have used TGID; scan both so a live opkg is never "missing".
         */
        for (int i = 0; i < thread_count; ++i) {
                thread_t *p = threads[i];
                if (!p || p->ring != 3 || p->state == THREAD_TERMINATED)
                        continue;
                if ((int)(p->tid ? p->tid : 1) == t->parent_tid)
                        return 1;
                if (p->process && (int)p->process->pid == t->parent_tid)
                        return 1;
        }
        return 0;
}

/* True if a TERMINATED child may be freed without wait4.
 * Linux: a waitable group-leader zombie stays until wait() or init reaps it.
 * CLONE_THREAD non-leaders are not wait(2) children. SIGCHLD IGN/NOCLDWAIT
 * marks exit_status 0x80000000 and may be freed immediately. */
static int thread_zombie_autoreap_ok(thread_t *t) {
        if (!t || t->state != THREAD_TERMINATED) return 0;
        if (thread_on_any_cpu_nolock(t)) return 0;
        if (t == &main_thread || thread_is_any_idle(t)) return 0;
        if (t->waiter_tid >= 0) return 0;
        /* IGN/NOCLDWAIT already dropped the process_t; the slot can go.
         * wait4 still holds a process pointer until thread_reap — do not
         * free a waitable zombie just because exit_status was overwritten. */
        if (t->exit_status == (int)0x80000000) {
                /* opkg xsystem: wget often exits during vfork-unfreeze before
                 * waitpid. IGN drop + reap here made waitpid(tgid) ECHILD. */
                if (thread_wait_parent_alive(t))
                        return 0;
                return t->process == NULL;
        }
        /* Non-leader thread: not a waitpid child. */
        if (t->process && t->process->leader && t->process->leader != t)
                return 1;
        /* Group leader / process zombie: never auto-reap. Init or the parent waits. */
        if (t->process)
                return 0;
        if (thread_wait_parent_alive(t))
                return 0;
        return 1;
}

/* Reparent living children of dead_parent to init (PID 1). Returns count moved. */
int thread_reparent_orphans(int dead_parent_tid) {
        int init_tid = thread_get_init_user_tid();
        if (init_tid < 0 || dead_parent_tid < 0) return 0;
        if (dead_parent_tid == init_tid) return 0;
        int n = 0;
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        for (int i = 0; i < thread_count; ++i) {
                thread_t *t = threads[i];
                if (!t) continue;
                if (t->parent_tid != dead_parent_tid) continue;
                t->parent_tid = init_tid;
                t->linux_ppid = 1;
                if (t->state != THREAD_TERMINATED)
                        n++;
        }
        release_irqrestore(&sched_lock, irqf);
        return n;
}

/* Drop zombies safe to reap without wait4 (httpd-style: parent exited, no living waiter). */
int thread_reap_unwaited_zombies(void) {
        int n = 0;
        for (;;) {
                thread_t *victim = NULL;
                unsigned long irqf;
                acquire_irqsave(&sched_lock, &irqf);
                for (int i = 1; i < thread_count; ++i) {
                        thread_t *t = threads[i];
                        if (!t) continue;
                        if (!thread_zombie_autoreap_ok(t)) continue;
                        threads[i] = NULL;
                        victim = t;
                        while (thread_count > 1 && threads[thread_count - 1] == NULL)
                                thread_count--;
                        break;
                }
                release_irqrestore(&sched_lock, irqf);
                if (!victim) break;
                thread_free_resources(victim);
                n++;
        }
        return n;
}

/* A real idle task: used when all other threads are BLOCKED/SLEEPING/TERMINATED.
   It must be a normal schedulable thread with its own saved context, otherwise
   the scheduler can end up "returning" into a terminated thread (e.g. after SYS_exit_group)
   when there are no READY threads. */
static void idle_task_entry(void) {
        for (;;) {
                /* Drive scheduling from a safe thread context.
                   IRQ handlers must not context_switch(), so when an interrupt
                   unblocks a thread (e.g. keyboard input waking a tty reader),
                   we rely on the idle task to notice READY threads and switch. */
                thread_schedule();
                asm volatile("sti; hlt" ::: "memory");
        }
}

void thread_init() {
        mm_init();
        process_init();
        memset(&main_thread, 0, sizeof(main_thread));
        (void)fpu_thread_init(&main_thread);
        main_thread.sched_target_cpu = -1;
        main_thread.state = THREAD_RUNNING;
        main_thread.tid = 0;
        /* Linux init_fs starts with 0022; PID 1 inherits it at exec. */
        main_thread.umask = 0022;
        main_thread.nice = 0;
        main_thread.ioprio = 0;
        main_thread.sched_fifo_seq = 0;
        main_thread.start_ticks = timer_ticks;
        main_thread.context.rflags = 0x202; // ensure IF set for idle/main thread
        main_thread.sleep_until = 0;
        //for (int i=0;i<THREAD_MAX_FD;i++) main_thread.fds[i]=NULL;
        sched_set_current(&main_thread);
        threads[0] = &main_thread;
        thread_count = 1;
        strncpy(main_thread.name, "idle", sizeof(main_thread.name));
        main_thread.name[sizeof(main_thread.name) - 1] = '\0';
        /* default credentials: root */
        main_thread.uid = main_thread.euid = main_thread.suid = 0;
        main_thread.gid = main_thread.egid = main_thread.sgid = 0;
        main_thread.ngroups = 1;
        main_thread.groups[0] = 0;
        main_thread.attached_tty = devfs_get_active();
        main_thread.attached_pty = -1;
        strncpy(main_thread.cwd, "/", sizeof(main_thread.cwd));
        main_thread.cwd[sizeof(main_thread.cwd) - 1] = '\0';
        main_thread.rseq_ptr = NULL;
        main_thread.parent_tid = -1;
        main_thread.linux_ppid = -1;
        main_thread.saved_user_rip = 0;
        main_thread.saved_user_rsp = 0;
        main_thread.waiter_tid = -1;
        main_thread.exit_status = 0;
        main_thread.exec_trampoline_flag = 0;
        main_thread.exec_trampoline_rip = 0;
        main_thread.exec_trampoline_rsp = 0;
        main_thread.exec_trampoline_rax = 0;
        main_thread.mm = mm_retain(mm_kernel());
        main_thread.bound_cpu = 0;

        for (int i = 0; i < SMP_MAX_CPUS; i++)
                idle_thread_by_cpu[i] = NULL;

        int ncpu = smp_cpu_count();
        if (ncpu > SMP_MAX_CPUS)
                ncpu = SMP_MAX_CPUS;
        for (int i = 0; i < ncpu; i++) {
                char iname[16];
                if (i < 10) {
                        memcpy(iname, "idle", 4);
                        iname[4] = (char)('0' + i);
                        iname[5] = '\0';
                } else {
                        memcpy(iname, "idle", 4);
                        iname[4] = (char)('0' + i / 10);
                        iname[5] = (char)('0' + i % 10);
                        iname[6] = '\0';
                }
                thread_t *it = thread_create(idle_task_entry, iname);
                if (it) {
                        it->nice = 19;
                        it->bound_cpu = i;
                        idle_thread_by_cpu[i] = it;
                }
        }
        /* After idlers exist; before this, pit_handler must not thread_schedule()
         * while threads[] / thread_count are being set up. */
        init = 1;
}

// для старта потока
static void thread_trampoline(void) {
        register void (*entry)(void) __asm__("r12");
        // Log RFLAGS at thread start to ensure IF bit is set in thread context
        unsigned long long _rflags = 0;
        asm volatile("pushfq; pop %%rax" : "=a"(_rflags));
        thread_t* _self = thread_current();
        int _tid = _self ? _self->tid : -1;
        if (_self && _self->parent_tid >= 0) {
                devel_printf("sched-fork[43] trampoline tid=%d entry=0x%llx rsp=0x%llx cr3=0x%llx\n",
                        _tid,
                        (unsigned long long)(uintptr_t)entry,
                        (unsigned long long)_self->context.rsp,
                        (unsigned long long)paging_read_cr3());
        }
        if (_tid == thread_get_init_user_tid()) {
                devel_printf("thread_trampoline: PID1 entry=0x%llx rflags=0x%x\n",
                        (unsigned long long)(uintptr_t)entry,
                        (unsigned int)_rflags);
        }
        entry();

        // Поток завершился - помечаем как завершенный
        thread_t* self = thread_current();
        if (self) {
                self->state = THREAD_TERMINATED;
        }

        // Переключаемся на другой поток
        thread_yield();

        // На всякий случай - если что-то пошло не так
        for (;;) {
                asm volatile("hlt");
        }
}

/* Select and publish under the same lock: an earlier availability check does
 * not reserve a slot while the thread and its stacks are being allocated. */
static int thread_publish_new(thread_t *t) {
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        int slot;
        for (slot = 1; slot < MAX_THREADS; slot++) {
                if (threads[slot] == NULL)
                        break;
        }
        if (slot == MAX_THREADS) {
                release_irqrestore(&sched_lock, irqf);
                return -1;
        }
        t->tid = slot;
        threads[slot] = t;
        if (slot >= thread_count) thread_count = slot + 1;
        if (t->state == THREAD_READY)
                t->sched_fifo_seq = ++sched_fifo_counter;
        release_irqrestore(&sched_lock, irqf);
        return 0;
}

static thread_t* thread_create_with_state(void (*entry)(void), const char* name, thread_state_t st) {
        /* Find a free slot so we can reuse reaped threads. */
        int slot = -1;
        unsigned long irqf0;
        acquire_irqsave(&sched_lock, &irqf0);
        for (int i = 1; i < MAX_THREADS; i++) {
                if (threads[i] == NULL) { slot = i; break; }
        }
        release_irqrestore(&sched_lock, irqf0);
        if (slot < 0) {
                (void)thread_reap_unwaited_zombies();
                acquire_irqsave(&sched_lock, &irqf0);
                for (int i = 1; i < MAX_THREADS; i++) {
                        if (threads[i] == NULL) { slot = i; break; }
                }
                release_irqrestore(&sched_lock, irqf0);
        }
        if (slot < 0) return NULL;
        thread_t* t = (thread_t*)kmalloc(sizeof(thread_t));
        if (!t) {
                (void)thread_reap_unwaited_zombies();
                t = (thread_t*)kmalloc(sizeof(thread_t));
                if (!t) return NULL;
        }
        memset(t, 0, sizeof(thread_t));
        if (fpu_thread_init(t) != 0) {
                kfree(t);
                return NULL;
        }
        t->bound_cpu = -1;
        t->sched_target_cpu = -1;
        void *stack_mem = kmalloc(KERNEL_STACK_SIZE + 16);
        if (!stack_mem) { kprintf("OOM thread: kmalloc(stack %u) failed\n", (unsigned)(KERNEL_STACK_SIZE + 16)); fpu_thread_destroy(t); kfree(t); return NULL; }
        t->kernel_stack = (uint64_t)stack_mem + KERNEL_STACK_SIZE;
        {
                void *sc_mem = kmalloc(SYSCALL_KSTACK_SIZE + 16);
                if (!sc_mem) {
                        kfree(stack_mem);
                        fpu_thread_destroy(t);
                        kfree(t);
                        return NULL;
                }
                t->syscall_kstack_raw = sc_mem;
                t->syscall_kstack_top = (uint64_t)sc_mem + SYSCALL_KSTACK_SIZE;
        }
        {
                uint64_t *kbuf = (uint64_t *)kmalloc(16 * sizeof(uint64_t));
                if (!kbuf) {
                        kfree(t->syscall_kstack_raw);
                        kfree((void *)((uintptr_t)t->kernel_stack - KERNEL_STACK_SIZE));
                        fpu_thread_destroy(t);
                        kfree(t);
                        return NULL;
                }
                t->syscall_frame_kbuf = kbuf;
        }
        uint64_t* stack = (uint64_t*)t->kernel_stack;
        // Ensure 16-byte alignment for the stack pointer before ret
        uint64_t sp = ((uint64_t)&stack[-1]) & ~0xFULL;
        *((uint64_t*)sp) = (uint64_t)thread_trampoline; // ret пойдёт на trampoline
        t->context.rsp = sp;
        t->context.r12 = (uint64_t)entry; // entry передаётся через r12
        t->context.rflags = 0x202;
        t->state = st;
        thread_t *creator = thread_current();
        t->nice = creator ? creator->nice : 0;
        t->ioprio = creator ? creator->ioprio : 0;
        t->umask = creator ? creator->umask : 0022;
        t->sched_fifo_seq = 0;
        t->sched_vruntime = creator ? creator->sched_vruntime : 0;
        t->sched_cpu_mask = creator ? creator->sched_cpu_mask : 0;
        t->start_ticks = timer_ticks;
        t->sleep_until = 0;
        strncpy(t->name, name, sizeof(t->name));
        t->name[sizeof(t->name) - 1] = '\0';
        /* default credentials (root) */
        t->uid = t->euid = t->suid = 0;
        t->gid = t->egid = t->sgid = 0;
        t->ngroups = 1;
        t->groups[0] = 0;
        t->attached_tty = -1;
        t->attached_pty = -1;
        t->user_brk_base = 0;
        t->user_brk_cur = 0;
        t->user_mmap_next = 0;
        t->user_mmap_hi = 0;
        t->mm_ptemplate = NULL;
        t->rseq_ptr = NULL;
        t->parent_tid = -1;
        t->linux_ppid = -1;
        t->saved_user_rip = 0;
        t->saved_user_rsp = 0;
        t->saved_user_rbx = 0;
        t->saved_user_rbp = 0;
        t->saved_user_r12 = 0;
        t->saved_user_r13 = 0;
        t->saved_user_r14 = 0;
        t->saved_user_r15 = 0;
        t->saved_user_rdi = 0;
        t->saved_user_rsi = 0;
        t->saved_user_rdx = 0;
        t->saved_user_r8 = 0;
        t->saved_user_r9 = 0;
        t->saved_user_r10 = 0;
        t->saved_user_r11 = 0;
        t->saved_user_rcx = 0;
        t->syscall_entry_rip = 0;
        t->fork_child_user_rip = 0;
        t->fork_locked_syscall_rip = 0;
        t->fork_child_trap_rip = 0;
        t->saved_syscall_frame = NULL;
        t->sc_a1 = t->sc_a2 = t->sc_a3 = t->sc_a4 = t->sc_a5 = t->sc_a6 = 0;
        t->fork_child_to_publish = NULL;
        t->proc_environ = NULL;
        t->proc_exe[0] = '\0';
        t->uaccess_begin = 0;
        t->uaccess_end = 0;
        t->uaccess_resume_rip = 0;
        t->uaccess_active = 0;
        t->pending_signals = 0;
        t->saved_sig_mask = 0;
        t->sas_ss_sp = 0;
        t->sas_ss_size = 0;
        t->sas_ss_flags = 2; /* SS_DISABLE */
        t->waiter_tid = -1;
        t->exit_status = 0;
        t->exec_trampoline_flag = 0;
        t->exec_trampoline_rip = 0;
        t->exec_trampoline_rsp = 0;
        t->exec_trampoline_rax = 0;
        {
                thread_t *tc = thread_current();
                if (tc && tc->mm) t->mm = mm_retain(tc->mm);
                else t->mm = mm_retain(mm_kernel());
        }
        strncpy(t->cwd, "/", sizeof(t->cwd));
        t->cwd[sizeof(t->cwd) - 1] = '\0';
        strncpy(t->fs_root, "/", sizeof(t->fs_root));
        t->fs_root[sizeof(t->fs_root) - 1] = '\0';
        if (thread_publish_new(t) != 0) {
                /* Another creator filled the table during allocation. */
                thread_free_resources(t);
                return NULL;
        }
        return t;
}

thread_t* thread_create(void (*entry)(void), const char* name) {
        return thread_create_with_state(entry, name, THREAD_READY);
}

thread_t* thread_create_blocked(void (*entry)(void), const char* name) {
        return thread_create_with_state(entry, name, THREAD_BLOCKED);
}

thread_t* thread_register_user(uint64_t user_rip, uint64_t user_rsp, const char* name){
        if (thread_count >= MAX_THREADS) return NULL;
        // Sanity checks: reject clearly invalid user contexts (entry==0 or tiny stack)
        if (user_rip == 0 || user_rsp < 0x1000) {
                klogprintf("fatal: refusing to register user thread with invalid rip=0x%llx rsp=0x%llx\n",
                               (unsigned long long)user_rip, (unsigned long long)user_rsp);
                return NULL;
        }
        thread_t* t = (thread_t*)kmalloc(sizeof(thread_t));
        if (!t) { kprintf("OOM thread_register_user: kmalloc(thread_t) failed\n"); return NULL; }
        memset(t, 0, sizeof(thread_t));
        if (fpu_thread_init(t) != 0) {
                kfree(t);
                return NULL;
        }
        {
                void *sc_mem = kmalloc(SYSCALL_KSTACK_SIZE + 16);
                if (!sc_mem) {
                        fpu_thread_destroy(t);
                        kfree(t);
                        return NULL;
                }
                t->syscall_kstack_raw = sc_mem;
                t->syscall_kstack_top = (uint64_t)sc_mem + SYSCALL_KSTACK_SIZE;
        }
        {
                uint64_t *kbuf = (uint64_t *)kmalloc(16 * sizeof(uint64_t));
                if (kbuf)
                        t->syscall_frame_kbuf = kbuf;
        }
        t->bound_cpu = 0;
        t->sched_target_cpu = -1;
        //for (int i=0;i<THREAD_MAX_FD;i++) t->fds[i]=NULL;
        t->ring = 3;
        t->user_rip = user_rip;
        t->user_stack = user_rsp;
        /* A registered task is not RUNNING until selected by thread_schedule(). */
        t->state = THREAD_READY;
        t->nice = 0;
        t->sched_fifo_seq = 0;
        t->start_ticks = timer_ticks;
        t->sleep_until = 0;
        t->tid = thread_count;
        strncpy(t->name, name ? name : "user", sizeof(t->name));
        t->name[sizeof(t->name) - 1] = '\0';
        /* initialize POSIX-ish job control ids */
        t->pgid = (int)t->tid;
        t->sid = (int)t->tid;
        /* inherit credentials, file descriptors and attached tty from current thread if available */
        thread_t *tc = thread_current();
        t->umask = 0022;
        if (tc) {
                t->nice = tc->nice;
                t->sched_vruntime = tc->sched_vruntime;
                t->sched_cpu_mask = tc->sched_cpu_mask;
                t->uid = tc->uid;
                t->euid = tc->euid;
                t->suid = tc->suid;
                t->gid = tc->gid;
                t->egid = tc->egid;
                t->sgid = tc->sgid;
                t->ngroups = tc->ngroups;
                if (t->ngroups < 0)
                    t->ngroups = 0;
                if (t->ngroups > AXON_NGROUPS_MAX)
                    t->ngroups = AXON_NGROUPS_MAX;
                if (t->ngroups > 0)
                    memcpy(t->groups, tc->groups, (size_t)t->ngroups * sizeof(gid_t));
                t->umask = tc->umask;
                /* copy fd table and bump refcount so close in parent doesn't free shared files (e.g. pipe) */
                for (int i = 0; i < THREAD_MAX_FD; i++) {
                    t->fds[i] = tc->fds[i];
                    if (t->fds[i]) {
                        fs_file_get(t->fds[i]);
                        fs_file_fd_open(t->fds[i]);
                    }
                }
                t->attached_tty = tc->attached_tty;
                t->attached_pty = tc->attached_pty;
                if (t->attached_tty < 0 && t->attached_pty < 0)
                    t->attached_tty = devfs_get_active();
                strncpy(t->cwd, tc->cwd[0] ? tc->cwd : "/", sizeof(t->cwd));
                t->cwd[sizeof(t->cwd) - 1] = '\0';
                strncpy(t->fs_root, tc->fs_root[0] ? tc->fs_root : "/", sizeof(t->fs_root));
                t->fs_root[sizeof(t->fs_root) - 1] = '\0';
        } else {
                t->uid = t->euid = t->suid = 0;
                t->gid = t->egid = t->sgid = 0;
                t->ngroups = 1;
                t->groups[0] = 0;
                t->attached_tty = devfs_get_active();
                t->attached_pty = -1;
        }
        if (!t->cwd[0]) { strncpy(t->cwd, "/", sizeof(t->cwd)); t->cwd[sizeof(t->cwd)-1] = '\0'; }
        if (!t->fs_root[0]) { strncpy(t->fs_root, "/", sizeof(t->fs_root)); t->fs_root[sizeof(t->fs_root)-1] = '\0'; }
        t->user_brk_base = 0;
        t->user_brk_cur = 0;
        t->user_mmap_next = 0;
        t->user_mmap_hi = 0;
        t->mm_ptemplate = NULL;
        t->rseq_ptr = NULL;
        t->parent_tid = -1;
        t->linux_ppid = -1;
        t->saved_user_rip = 0;
        t->saved_user_rsp = 0;
        t->saved_user_rbx = 0;
        t->saved_user_rbp = 0;
        t->saved_user_r12 = 0;
        t->saved_user_r13 = 0;
        t->saved_user_r14 = 0;
        t->saved_user_r15 = 0;
        t->saved_user_rdi = 0;
        t->saved_user_rsi = 0;
        t->saved_user_rdx = 0;
        t->saved_user_r8 = 0;
        t->saved_user_r9 = 0;
        t->saved_user_r10 = 0;
        t->saved_user_r11 = 0;
        t->saved_user_rcx = 0;
        t->syscall_entry_rip = 0;
        t->fork_child_user_rip = 0;
        t->fork_locked_syscall_rip = 0;
        t->fork_child_trap_rip = 0;
        t->saved_syscall_frame = NULL;
        t->sc_a1 = t->sc_a2 = t->sc_a3 = t->sc_a4 = t->sc_a5 = t->sc_a6 = 0;
        t->fork_child_to_publish = NULL;
        t->proc_environ = NULL;
        t->proc_exe[0] = '\0';
        t->uaccess_begin = 0;
        t->uaccess_end = 0;
        t->uaccess_resume_rip = 0;
        t->uaccess_active = 0;
        t->pending_signals = 0;
        t->saved_sig_mask = 0;
        t->sas_ss_sp = 0;
        t->sas_ss_size = 0;
        t->sas_ss_flags = 2; /* SS_DISABLE */
        t->waiter_tid = -1;
        t->exit_status = 0;
        t->exec_trampoline_flag = 0;
        t->exec_trampoline_rip = 0;
        t->exec_trampoline_rsp = 0;
        t->exec_trampoline_rax = 0;
        {
                thread_t *tc = thread_current();
                if (tc && tc->mm) t->mm = mm_retain(tc->mm);
                else t->mm = mm_retain(mm_kernel());
        }
        /* Publish under sched_lock: two CPUs registering concurrently must not
         * pick the same slot / overwrite each other (T26). tid is re-assigned
         * here (== slot) so pgid/sid below match the final, unique id. */
        {
                unsigned long irqf;
                acquire_irqsave(&sched_lock, &irqf);
                int slot = thread_count;
                if (slot >= MAX_THREADS) {
                        release_irqrestore(&sched_lock, irqf);
                        thread_free_resources(t);
                        return NULL;
                }
                t->tid = slot;
                t->pgid = slot;
                t->sid = slot;
                threads[thread_count++] = t;
                t->sched_fifo_seq = ++sched_fifo_counter;
                release_irqrestore(&sched_lock, irqf);
        }
        return t;
}

int thread_get_init_user_tid(void) {
        return init_user_tid;
}

// Entry for kernel-created user threads: set up per-thread kernel stack as TSS, mark as current_user
// then enter user mode at saved rip/rsp. This function is used as the entry point passed to thread_create().
void user_thread_entry(void) {
	thread_t *self = thread_current();
	devel_printf("user_thread_entry: entered self=0x%llx tid=%d init=%d\n",
		(unsigned long long)(uintptr_t)self,
		self ? (int)self->tid : -1,
		thread_get_init_user_tid());
	/* Если init_tid ещё не установлен (ранний PID1 или shebang-интерпретатор),
	   фиксируем первым вошедшим в ring3 потоком. Это гарантирует трассировку syscalls. */
	if (self && thread_get_init_user_tid() < 0)
		thread_mark_init_user(self);
	if (!self) {
		for (;;) asm volatile("hlt");
	}
	// mark as user thread
	self->ring = 3;
	thread_set_current_user(self);
	if (!self->kernel_stack) {
		void *ks = kmalloc(KERNEL_STACK_SIZE + 16);
		if (ks)
			self->kernel_stack = (uint64_t)ks + KERNEL_STACK_SIZE;
	}
	/* Keep stack metadata consistent with the RSP we are about to run (exec layout vs live use). */
	if (self->user_stack) {
		uintptr_t us = (uintptr_t)self->user_stack;
		uintptr_t sb = (us > (uintptr_t)USER_STACK_SIZE) ? (us - (uintptr_t)USER_STACK_SIZE) : 0x200000u;
		uintptr_t se = sb + (uintptr_t)USER_STACK_SIZE + (uintptr_t)USER_TLS_SIZE;
		if (se > (uintptr_t)USER_STACK_TOP)
			se = (uintptr_t)USER_STACK_TOP;
		if (self->user_stack_base == 0)
			self->user_stack_base = sb;
		if (self->user_stack_limit == 0)
			self->user_stack_limit = se;
	}
	tss_set_rsp0(self->kernel_stack);
	syscall_bind_kstack_for_thread(self);
	// restore user FS base (TLS) so user code can access fs-relative data like stack-protector
	{
		uint64_t fsbase = self->user_fs_base;
		uint32_t msr = 0xC0000100u; /* MSR_FS_BASE */
		/* Read current MSR_FS_BASE for debug */
		{
			uint32_t _lo = 0, _hi = 0;
			asm volatile("rdmsr" : "=a"(_lo), "=d"(_hi) : "c"(msr));
			uint64_t cur = ((uint64_t)_hi << 32) | _lo;
			qemu_debug_printf("user_thread_entry: rdmsr before set MSR_FS_BASE=0x%llx target=0x%llx tid=%d\n",
			                  (unsigned long long)cur, (unsigned long long)fsbase, (int)self->tid);
		}
		/* Write desired FS base then verify by reading back */
		{
			uint32_t lo = (uint32_t)(fsbase & 0xFFFFFFFFu);
			uint32_t hi = (uint32_t)(fsbase >> 32);
			asm volatile("wrmsr" :: "c"(msr), "a"(lo), "d"(hi));
			uint32_t _lo = 0, _hi = 0;
			asm volatile("rdmsr" : "=a"(_lo), "=d"(_hi) : "c"(msr));
			uint64_t after = ((uint64_t)_hi << 32) | _lo;
			qemu_debug_printf("user_thread_entry: rdmsr after set MSR_FS_BASE=0x%llx tid=%d\n",
			                  (unsigned long long)after, (int)self->tid);
		}
	}
	asm volatile("xor %%rax, %%rax" ::: "rax");
	qemu_debug_printf("user_thread_entry: entering user mode rip=0x%llx rsp=0x%llx tid=%d\n",
			  (unsigned long long)self->user_rip,
			  (unsigned long long)self->user_stack,
			  (int)self->tid);
	if (self->tid == (uint64_t)thread_get_init_user_tid()) {
		devel_printf("user_thread_entry: PID1 rip=0x%llx rsp=0x%llx fs=0x%llx\n",
			(unsigned long long)self->user_rip,
			(unsigned long long)self->user_stack,
			(unsigned long long)self->user_fs_base);
	}
	/* Install the task mm before ring3 (Linux switch_mm). */
	if (self->mm)
		mm_switch(self->mm);
	/* Init path never calls mark_broad_user_ranges; ensure full user mappings before user mode.
	   fork/vfork/clone3 children set user_stack_base; re-marking their private mm causes #PF. */
	if (self->user_stack_base == 0 &&
	    (uintptr_t)self->user_rip != (uintptr_t)USER_VFORK_TRAMP)
		exec_ensure_user_mappings();
	// Jump to user mode
	enter_user_mode(self->user_rip, self->user_stack);
	// Should not return
	for (;;) asm volatile("hlt");
}

static int thread_fd_alloc_flags(struct fs_file *file, int cloexec) {
    if (!file) return -1;
    thread_t *cur = thread_current();
    if (!cur || cur->ring != 3)
        cur = thread_get_current_user();
    if (!cur) return -1;
    if (fs_file_account(file) != 0) return -23; /* ENFILE */
    unsigned long flags;
    acquire_irqsave(&sched_lock, &flags);
    uint64_t limit = cur->process ? cur->process->rlim_nofile_cur : THREAD_MAX_FD;
    if (limit > THREAD_MAX_FD) limit = THREAD_MAX_FD;
    for (int i = 0; i < (int)limit; i++) {
        struct fs_file *existing = cur->process ?
                cur->process->fds[i] : cur->fds[i];
        if (existing == NULL) {
            cur->fds[i] = file;
            if (cur->process) {
                    cur->process->fds[i] = file;
                    cur->process->fd_cloexec[i] = !!cloexec;
            }
            /*
             * Adopt the creator's existing open-file reference. Creating a
             * descriptor is not dup(): callers pass a newly opened/allocated
             * fs_file with refcount 1. Incrementing here left an unowned
             * reference behind, leaking every open and preventing pipe EOF.
             */
            if (file->refcount <= 0)
                    file->refcount = 1;
            fs_file_fd_open(file);
            release_irqrestore(&sched_lock, flags);
            return i;
        }
    }
    release_irqrestore(&sched_lock, flags);
    return -24; /* EMFILE */
}

int thread_fd_alloc(struct fs_file *file) {
    return thread_fd_alloc_flags(file, 0);
}

int thread_fd_alloc_cloexec(struct fs_file *file) {
    return thread_fd_alloc_flags(file, 1);
}

/* Thread fd slots mirror the process table without owning references.  Clear
 * every mirror before the shared descriptor can release its file object. */
static void thread_fd_clear_mirrors_locked(process_t *process, int fd) {
    if (!process || fd < 0 || fd >= THREAD_MAX_FD) return;
    for (int i = 0; i < thread_count; ++i) {
        thread_t *t = threads[i];
        if (t && t->process == process) t->fds[fd] = NULL;
    }
}

struct fs_file *thread_fd_take_ref(thread_t *cur, int fd) {
    if (!cur || fd < 0 || fd >= THREAD_MAX_FD) return NULL;
    unsigned long flags;
    acquire_irqsave(&sched_lock, &flags);
    struct fs_file *file = cur->process ? cur->process->fds[fd] : cur->fds[fd];
    if (file) fs_file_get(file);
    release_irqrestore(&sched_lock, flags);
    return file;
}

static int thread_fd_close_if(thread_t *cur, int fd, int cloexec_only) {
    static int pipe_fd_trace_left = 160;
    if (!cur || fd < 0 || fd >= THREAD_MAX_FD) return -1;
    unsigned long flags;
    acquire_irqsave(&sched_lock, &flags);
    if (cloexec_only && (!cur->process || !cur->process->fd_cloexec[fd])) {
        release_irqrestore(&sched_lock, flags);
        return -1;
    }
    struct fs_file *f = cur->process ? cur->process->fds[fd] : cur->fds[fd];
    if (!f) {
        release_irqrestore(&sched_lock, flags);
        return -1;
    }
    cur->fds[fd] = NULL;
    if (cur->process) {
        cur->process->fds[fd] = NULL;
        cur->process->fd_cloexec[fd] = 0;
        thread_fd_clear_mirrors_locked(cur->process, fd);
    }
    release_irqrestore(&sched_lock, flags);
    if (f->type == FS_TYPE_PIPE && pipe_fd_trace_left-- > 0)
        devel_printf("pipe-fd: close tid=%d fd=%d end=%c file=%p ref=%d pipe=%p\n",
                (int)(cur->tid ? cur->tid : 1), fd,
                fs_pipe_is_write_end(f) ? 'W' : 'R',
                (void *)f, f->refcount, f->driver_private);
    fs_file_fd_close(f);
    fs_file_free(f);
    return 0;
}

int thread_fd_close_for(thread_t *cur, int fd) {
    return thread_fd_close_if(cur, fd, 0);
}

int thread_fd_close_cloexec_for(thread_t *cur, int fd) {
    return thread_fd_close_if(cur, fd, 1);
}

int thread_fd_close(int fd) {
    thread_t *cur = thread_current();
    if (!cur || cur->ring != 3 || cur->state != THREAD_RUNNING)
        cur = thread_get_current_user();
    return thread_fd_close_for(cur, fd);
}

int thread_fd_dup_min(thread_t *cur, int oldfd, int minfd, int cloexec) {
    if (!cur || oldfd < 0 || oldfd >= THREAD_MAX_FD ||
        minfd < 0 || minfd >= THREAD_MAX_FD) return -1;
    unsigned long flags;
    acquire_irqsave(&sched_lock, &flags);
    struct fs_file *f = cur->process ?
        cur->process->fds[oldfd] : cur->fds[oldfd];
    if (!f) {
        release_irqrestore(&sched_lock, flags);
        return -1;
    }
    uint64_t limit = cur->process ? cur->process->rlim_nofile_cur : THREAD_MAX_FD;
    if (limit > THREAD_MAX_FD) limit = THREAD_MAX_FD;
    for (int i = minfd; i < (int)limit; i++) {
        if ((cur->process ? cur->process->fds[i] : cur->fds[i]) == NULL) {
            cur->fds[i] = f;
            if (cur->process) {
                cur->process->fds[i] = f;
                cur->process->fd_cloexec[i] = !!cloexec;
            }
            fs_file_get(f);
            fs_file_fd_open(f);
            release_irqrestore(&sched_lock, flags);
            return i;
        }
    }
    release_irqrestore(&sched_lock, flags);
    return -24;
}

int thread_fd_dup(int oldfd) {
    thread_t *cur = thread_current();
    if (!cur || cur->ring != 3)
        cur = thread_get_current_user();
    return thread_fd_dup_min(cur, oldfd, 0, 0);
}

int thread_fd_dup2(int oldfd, int newfd) {
    thread_t *cur = thread_current();
    if (!cur || cur->ring != 3)
        cur = thread_get_current_user();
    if (!cur || oldfd < 0 || oldfd >= THREAD_MAX_FD || newfd < 0 || newfd >= THREAD_MAX_FD) return -1;
    unsigned long flags;
    acquire_irqsave(&sched_lock, &flags);
    struct fs_file *f = cur->process ?
        cur->process->fds[oldfd] : cur->fds[oldfd];
    if (!f) {
        release_irqrestore(&sched_lock, flags);
        return -1;
    }
    if (oldfd == newfd) {
        release_irqrestore(&sched_lock, flags);
        return newfd;
    }
    /* process->fds is authoritative for a process. */
    struct fs_file *replaced = cur->process ?
        cur->process->fds[newfd] : cur->fds[newfd];
    cur->fds[newfd] = NULL;
    if (cur->process) {
        cur->process->fds[newfd] = NULL;
        /* Linux dup2 clears close-on-exec on the new descriptor. */
        cur->process->fd_cloexec[newfd] = 0;
        thread_fd_clear_mirrors_locked(cur->process, newfd);
    }
    cur->fds[newfd] = f;
    if (cur->process)
        cur->process->fds[newfd] = f;
    fs_file_get(f);
    fs_file_fd_open(f);
    release_irqrestore(&sched_lock, flags);
    if (replaced) {
        fs_file_fd_close(replaced);
        fs_file_free(replaced);
    }
    return newfd;
}

int thread_fd_isatty(int fd) {
    thread_t *cur = thread_current();
    if (!cur || cur->ring != 3)
        cur = thread_get_current_user();
    if (!cur || fd < 0 || fd >= THREAD_MAX_FD) return 0;
    struct fs_file *f = cur->process ? cur->process->fds[fd] : cur->fds[fd];
    if (!f) return 0;
    return devfs_is_tty_file(f);
}

thread_t* thread_current(void) {
        return current_cpu[smp_sched_cpu_id()];
}

void thread_request_resched(void) {
        int cpu = smp_sched_cpu_id();
        if (cpu >= 0 && cpu < SMP_MAX_CPUS)
                need_resched[cpu] = 1;
}

void thread_cond_resched(void) {
        int cpu = smp_sched_cpu_id();
        if (cpu < 0 || cpu >= SMP_MAX_CPUS || !need_resched[cpu])
                return;
        /* Leave the flag set so thread_schedule() can expire the current slice
         * when another READY task is waiting (tty reader after keypress). */
        thread_schedule();
}

/* If a ring-3 thread is spinning, run pthread helpers / syscall waiters (OpenSSL init). */
void thread_ring3_preempt_if_waiters(void) {
        thread_t *cur = thread_current();
        if (!cur || cur->ring != 3 || cur->state != THREAD_RUNNING)
                return;
        if (thread_has_ready_on_cpu(smp_sched_cpu_id())) {
                thread_request_resched();
                thread_schedule();
        }
}

void thread_yield() {
        thread_schedule();
}

void thread_stop(int pid) {
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        for (int i = 0; i < thread_count; ++i) {
                if (threads[i] && threads[i]->tid == pid && threads[i]->state != THREAD_TERMINATED) {
                        kprintf("thread_stop: stopping tid=%d name=%s\n", pid, threads[i]->name);
                        threads[i]->state = THREAD_TERMINATED;
                    threads[i]->sleep_until = 0;
                    release_irqrestore(&sched_lock, irqf);
                        return;
                }
        }
        release_irqrestore(&sched_lock, irqf);
        klogprintf("thread_stop: thread %d not found or already terminated\n", pid);
}

void thread_block(int pid) {
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        thread_t *t = thread_get(pid);
        if (t && t->state == THREAD_BLOCKED) {
                t->sleep_until = 0;
                release_irqrestore(&sched_lock, irqf);
                return; /* idempotent — vfork arms block twice */
        }
        if (t && t->state != THREAD_TERMINATED) {
                thread_account_block_nolock(t);
                t->state = THREAD_BLOCKED;
                t->sleep_until = 0;
                release_irqrestore(&sched_lock, irqf);
                return;
        }
        release_irqrestore(&sched_lock, irqf);
        klogprintf("thread_block: thread %d not found or terminated\n", pid);
}

int thread_block_current_atomic(void) {
        unsigned long irqf;
        int blocked = 0;
        acquire_irqsave(&sched_lock, &irqf);
        thread_t *cur = thread_current();
        if (cur && cur->state == THREAD_RUNNING) {
                thread_account_block_nolock(cur);
                cur->state = THREAD_BLOCKED;
                cur->sleep_until = 0;
                blocked = 1;
        }
        release_irqrestore(&sched_lock, irqf);
        return blocked;
}

void thread_block_with_timeout(int pid, uint32_t timeout_ms) {
        uint32_t deadline = timeout_ms ? thread_deadline_ms(timeout_ms) : 0;
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        thread_t *t = thread_get(pid);
        if (t && t->state != THREAD_BLOCKED && t->state != THREAD_TERMINATED) {
                thread_account_block_nolock(t);
                t->state = THREAD_BLOCKED;
                t->sleep_until = deadline;
        }
        release_irqrestore(&sched_lock, irqf);
}

void thread_sleep(uint32_t ms) {
        if (ms == 0) return;

        /* Use common timer ticks so sleep works even when PIT is disabled (APIC timer). */
        thread_t *c = thread_current();
        if (!c)
                return;
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        thread_account_block_nolock(c);
        c->sleep_until = thread_deadline_ms(ms);
        c->state = THREAD_SLEEPING;
        release_irqrestore(&sched_lock, irqf);
        thread_yield();
}

void thread_schedule() {
        /* Run pending power actions in normal thread context (not IRQ-only idle). */
        power_poll();

        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);

        /* Auto-reap zombies and wake expired timers.  The timer tick already
         * ran the global timeout scan (thread_wake_expired_timeouts), so on the
         * common IRQ-driven path that half is skipped; yield/block-only calls
         * still get it inline.  One merged pass instead of two full scans. */
        int do_timeout = !g_timeouts_scanned;
        g_timeouts_scanned = 0;
        uint32_t now = (uint32_t)pit_get_time_ms();
        for (int i = 1; i < thread_count; ++i) {
                thread_t *t = threads[i];
                if (!t) continue;
                if (thread_zombie_autoreap_ok(t)) {
                        /* Remove from table under lock; free after releasing lock. */
                        threads[i] = NULL;
                        /* shrink high-water mark when top slots are empty */
                        while (thread_count > 1 && threads[thread_count - 1] == NULL)
                                thread_count--;
                        release_irqrestore(&sched_lock, irqf);
                        thread_free_resources(t);
                        acquire_irqsave(&sched_lock, &irqf);
                        /* restart scan because arrays changed */
                        i = 0;
                        continue;
                }
                if (do_timeout && t->sleep_until != 0 &&
                    (t->state == THREAD_SLEEPING || t->state == THREAD_BLOCKED) &&
                    thread_time_after_eq32(now, t->sleep_until)) {
                        t->sleep_until = 0;
                        thread_note_ready_nolock(t);
                }
        }

        thread_t *cur = thread_current();
        if (!cur) {
                int cid = smp_sched_cpu_id();
                thread_t *d = (cid == 0) ? &main_thread : idle_thread_by_cpu[cid];
                if (!d && cid != 0) {
                        release_irqrestore(&sched_lock, irqf);
                        for (;;)
                                asm volatile("cli; hlt" ::: "memory");
                }
                if (!d)
                        d = &main_thread;
                sched_set_current(d);
                cur = d;
                cur->sched_target_cpu = -1;
                cur->state = THREAD_RUNNING;
                release_irqrestore(&sched_lock, irqf);
                return;
        }

        /* CFS-like fairness: lowest weighted runtime first, FIFO as a tie
           breaker. nice affects CPU share, never absolute eligibility. */
        thread_t *pick = NULL;
        uint64_t best_vruntime = 0;
        uint32_t best_seq = 0;
        int my_cpu = smp_sched_cpu_id();
        thread_t *my_idle = NULL;
        if (my_cpu >= 0 && my_cpu < SMP_MAX_CPUS)
                my_idle = idle_thread_by_cpu[my_cpu];

        /*
         * Slice expiry: a RUNNING htop/poll task otherwise keeps the BSP forever
         * while a tty reader sits READY after keyboard unblock. Requeue current
         * with a bumped vruntime so the waiter wins the next pick.
         */
        if (my_cpu >= 0 && my_cpu < SMP_MAX_CPUS && need_resched[my_cpu] &&
            cur && cur->state == THREAD_RUNNING && !thread_is_any_idle(cur)) {
                int peer_ready = 0;
                for (int i = 0; i < thread_count; ++i) {
                        thread_t *t = threads[i];
                        if (t == cur)
                                continue;
                        if (thread_ready_on_cpu_nolock(t, my_cpu)) {
                                peer_ready = 1;
                                break;
                        }
                }
                need_resched[my_cpu] = 0;
                if (peer_ready) {
                        /* One slice, not *8: syscall-return cond_resched was
                         * starving wget/opkg (~1s openat tails on a 10ms tick). */
                        cur->sched_vruntime += thread_vruntime_delta(cur);
                        thread_note_ready_nolock(cur);
                }
        } else if (my_cpu >= 0 && my_cpu < SMP_MAX_CPUS) {
                need_resched[my_cpu] = 0;
        }

        for (int pass = 0; pass < 2 && !pick; pass++) {
                for (int i = 0; i < thread_count; ++i) {
                        thread_t *t = threads[i];
                        if (!t || t->state != THREAD_READY)
                                continue;
                        /* Frozen vfork parent must not run (see note_ready guard). */
                        if (t->vfork_waiting)
                                continue;
                         /*
                          * Keep userspace on the boot CPU by default. Per-CPU
                          * syscall entry does not resolve concurrent page-table
                          * changes or remote TLB invalidation.
                         */
#if !defined(AXON_EXPERIMENTAL_SMP) || !AXON_EXPERIMENTAL_SMP
                        if (t->ring == 3 && my_cpu != 0)
                                continue;
#endif
                        if ((int)(t->tid ? t->tid : 1) == thread_get_init_user_tid()) {
                                static int pid1_see_left = 24;
                                if (pid1_see_left-- > 0)
                                        devel_printf("sched: see PID1 pass=%d tid=%d state=%d rsp=0x%llx bound=%d cpu=%d\n",
                                                pass,
                                                (int)t->tid,
                                                (int)t->state,
                                                (unsigned long long)t->context.rsp,
                                                t->bound_cpu,
                                                my_cpu);
                        }
                        if (t->bound_cpu >= 0 && t->bound_cpu != my_cpu)
                                continue;
                        if (!thread_is_any_idle(t) &&
                            !thread_ready_on_cpu_nolock(t, my_cpu))
                                continue;
                        if (pass == 0 && thread_is_any_idle(t))
                                continue;
                        if (pass == 1 && thread_is_any_idle(t) && t != my_idle)
                                continue;
                        if (!thread_context_valid(t)) {
                                if ((int)(t->tid ? t->tid : 1) == thread_get_init_user_tid()) {
                                        kprintf("sched: PID1 context invalid t=0x%llx rsp=0x%llx kstack=0x%llx\n",
                                                (unsigned long long)(uintptr_t)t,
                                                (unsigned long long)t->context.rsp,
                                                (unsigned long long)t->kernel_stack);
                                }
                                t->state = THREAD_TERMINATED;
                                continue;
                        }
                        if (pick == NULL ||
                            t->sched_vruntime < best_vruntime ||
                            (t->sched_vruntime == best_vruntime &&
                             t->sched_fifo_seq < best_seq)) {
                                pick = t;
                                best_vruntime = t->sched_vruntime;
                                best_seq = t->sched_fifo_seq;
                        }
                }
        }

        if (pick == cur) {
                /* Slice-expiry may have marked us READY for fair picking; if we
                 * keep the CPU, restore RUNNING so blockers and preempt checks
                 * still see an active task. */
                if (cur && cur->state == THREAD_READY)
                        cur->state = THREAD_RUNNING;
                release_irqrestore(&sched_lock, irqf);
                return;
        }

        if (pick) {
                thread_t *prev = cur;
                if ((int)(pick->tid ? pick->tid : 1) == thread_get_init_user_tid()) {
                        static int pid1_sw_left = 24;
                        if (pid1_sw_left-- > 0)
                                devel_printf("sched: switching to PID1 from tid=%d prev_state=%d pick_rsp=0x%llx\n",
                                        prev ? (int)prev->tid : -1,
                                        prev ? (int)prev->state : -1,
                                        (unsigned long long)pick->context.rsp);
                }
                if (!thread_context_valid(prev)) {
                        prev = &main_thread;
                        sched_set_current(&main_thread);
                        cur = &main_thread;
                }
                sched_set_current(pick);
                cur = pick;
                if (cur->bound_cpu == my_cpu && !thread_is_any_idle(cur))
                        cur->bound_cpu = -1;
                cur->sched_target_cpu = -1;
                cur->state = THREAD_RUNNING;
                if (cur->kernel_stack) {
                        tss_set_rsp0(cur->kernel_stack);
                }
                if (cur->ring == 3)
                        thread_set_current_user(cur);
                else
                        thread_set_current_user(NULL);
                if (cur->ring == 3) {
                        set_user_fs_base(cur->user_fs_base);
                } else {
                        set_user_fs_base(0);
                }
                int dbg_fork_first = DEVEL_DEBUG && cur->ring == 3 && cur->parent_tid >= 0 &&
                        cur->fork_child_user_rip != 0;
                if (dbg_fork_first) {
                        uint64_t live_rsp = 0, live_pa = 0, child_rsp_pa = 0;
                        asm volatile("mov %%rsp, %0" : "=r"(live_rsp));
                        int live_rc = mm_va_leaf_pa(cur->mm, live_rsp, &live_pa);
                        int child_rc = mm_va_leaf_pa(cur->mm, cur->context.rsp,
                                                    &child_rsp_pa);
                        devel_printf("sched-fork[40] tid=%d mm=0x%llx live-rsp=0x%llx/%d->0x%llx "
                                "child-rsp=0x%llx/%d->0x%llx ret=0x%llx entry=0x%llx\n",
                                (int)(cur->tid ? cur->tid : 1),
                                (unsigned long long)(cur->mm ? cur->mm->cr3 : 0),
                                (unsigned long long)live_rsp, live_rc,
                                (unsigned long long)live_pa,
                                (unsigned long long)cur->context.rsp, child_rc,
                                (unsigned long long)child_rsp_pa,
                                (unsigned long long)(cur->context.rsp
                                    ? *(uint64_t *)(uintptr_t)cur->context.rsp : 0),
                                (unsigned long long)cur->context.r12);
                }
                mm_switch(cur->mm);
                if (dbg_fork_first)
                        devel_printf("sched-fork[41] child cr3 active=0x%llx\n",
                                (unsigned long long)paging_read_cr3());
                syscall_bind_kstack_for_thread(cur);
                if (!thread_context_valid(cur)) {
                        cur->state = THREAD_TERMINATED;
                        sched_set_current(&main_thread);
                        cur = &main_thread;
                        cur->sched_target_cpu = -1;
                        cur->state = THREAD_RUNNING;
                        release_irqrestore(&sched_lock, irqf);
                        return;
                }
                fpu_switch(prev, cur);
                if (dbg_fork_first)
                        devel_printf("sched-fork[42] fpu ready; switching context\n");
                context_switch_with_prev(&prev->context, &cur->context, prev);
                restore_irqflags(irqf);
                return;
        }

        if (cur->state == THREAD_RUNNING) {
                release_irqrestore(&sched_lock, irqf);
                return;
        }
        if (my_idle && cur != my_idle && thread_context_valid(my_idle)) {
                thread_t *prev = cur;
                if (!thread_context_valid(prev))
                        prev = &main_thread;
                sched_set_current(my_idle);
                cur = my_idle;
                cur->sched_target_cpu = -1;
                cur->state = THREAD_RUNNING;
                mm_switch(cur->mm);
                fpu_switch(prev, cur);
                context_switch_with_prev(&prev->context, &cur->context, prev);
                restore_irqflags(irqf);
                return;
        }
        sched_set_current(&main_thread);
        cur = &main_thread;
        cur->sched_target_cpu = -1;
        cur->state = THREAD_RUNNING;
        mm_switch(cur->mm);
        release_irqrestore(&sched_lock, irqf);
}

void thread_unblock(int pid) {
        unsigned long irqf;
        int woke = 0;
        acquire_irqsave(&sched_lock, &irqf);
        thread_t *t = thread_get(pid);
        if (t && (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING)) {
                t->sleep_until = 0;
                thread_note_ready_nolock(t);
                woke = t->state == THREAD_READY;
        }
        release_irqrestore(&sched_lock, irqf);
        /* Keyboard/pipe wakeups must be visible to the next schedule point —
         * otherwise a busy htop syscall keeps the shell READY but unscheduled. */
        if (woke)
                thread_request_resched();
}

/* Wake a fork child only after the parent syscall frame is complete. */
void thread_unblock_fork_child(int pid) {
        unsigned long irqf;
        int cpu = smp_sched_cpu_id();
        int woke = 0;
        acquire_irqsave(&sched_lock, &irqf);
        thread_t *t = thread_get(pid);
        if (t) {
                /* Keep the first post-fork dispatch on the parent's CPU; another
                   CPU can otherwise run the child before the parent has iretq'd. */
                if (cpu >= 0 && cpu < SMP_MAX_CPUS)
                        t->bound_cpu = cpu;
                if (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING) {
                        thread_t *cur = current_cpu[cpu >= 0 && cpu < SMP_MAX_CPUS ? cpu : 0];
                        t->sleep_until = 0;
                        /*
                         * Linux wake_up_new_task / place_entity: put the child
                         * ahead of the forking parent so vfork/waitpid do not
                         * sit an extra timer quantum (felt as ~1s under load).
                         */
                        if (cur && cur->sched_vruntime > 0)
                                t->sched_vruntime = cur->sched_vruntime - 1;
                        else
                                t->sched_vruntime = 0;
                        thread_note_ready_nolock(t);
                        /* note_ready bumps fifo_seq; win equal-vruntime ties. */
                        t->sched_fifo_seq = 0;
                        woke = t->state == THREAD_READY;
                }
        }
        release_irqrestore(&sched_lock, irqf);
        if (woke)
                thread_request_resched();
}

/* SIGINT (Ctrl+C): terminate all threads in the foreground process group. */
void thread_send_sigint_to_pgrp(int pgrp) {
        if (pgrp < 0) return;
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        for (int i = 0; i < thread_count; ++i) {
                thread_t *t = threads[i];
                if (!t) continue;
                if (t->pgid != pgrp) continue;
                if (t->state != THREAD_TERMINATED) {
                        t->pending_signals |= (1ULL << (2 - 1)); /* SIGINT */
                        if (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING) {
                                t->sleep_until = 0;
                                thread_note_ready_nolock(t);
                        }
                }
        }
        release_irqrestore(&sched_lock, irqf);
}

/* SIGHUP: used when activating an empty VT so init respawns getty on the visible console. */
void thread_send_sighup_to_pgrp(int pgrp) {
        if (pgrp < 0) return;
        unsigned long irqf;
        acquire_irqsave(&sched_lock, &irqf);
        for (int i = 0; i < thread_count; ++i) {
                thread_t *t = threads[i];
                if (!t) continue;
                if (t->pgid != pgrp) continue;
                if (t->state == THREAD_TERMINATED) continue;
                t->pending_signals |= (1ULL << (1 - 1)); /* SIGHUP */
                if (t->state == THREAD_BLOCKED || t->state == THREAD_SLEEPING) {
                        t->sleep_until = 0;
                        thread_note_ready_nolock(t);
                }
        }
        release_irqrestore(&sched_lock, irqf);
}

// get thread info by pid
thread_t* thread_get(int pid) {
        /* Scheduler TIDs are table slots in both create paths. Linux TGIDs
         * are separate process identities; never scan or interpret them here. */
        if (pid < 0 || pid >= MAX_THREADS) return NULL;
        thread_t *t = threads[pid];
        return t && t->tid == (uint64_t)(unsigned)pid ? t : NULL;
}

thread_t* thread_find_child_of(int parent_tid) {
        for (int i = 0; i < thread_count; ++i) {
                if (threads[i] && threads[i]->parent_tid == parent_tid) return threads[i];
        }
        return NULL;
}

thread_t* thread_get_by_index(int idx) {
    if (idx < 0 || idx >= thread_count) return NULL;
    return threads[idx];
}

int thread_get_pid(const char* name) {
        for (int i = 0; i < thread_count; ++i) {
                if (threads[i] && strcmp(threads[i]->name, name) == 0) {
                        return threads[i]->tid;
                }
        }
        return -1;
}

int thread_get_state(int pid) {
        for (int i = 0; i < thread_count; ++i) {
                if (threads[i] && threads[i]->tid == pid) {
                        return threads[i]->state;
                }
        }
        return -1;
}

int thread_get_count() {
        return thread_count;
}

thread_t* thread_get_current_user(void) {
        int cpu = smp_sched_cpu_id();
        if (cpu < 0 || cpu >= SMP_MAX_CPUS)
                cpu = 0;
        return current_user[cpu];
}

void thread_set_current_user(thread_t* t) {
        int cpu = smp_sched_cpu_id();
        if (cpu < 0 || cpu >= SMP_MAX_CPUS)
                cpu = 0;
        current_user[cpu] = t;
}

void thread_set_current(thread_t *t) {
        if (!t) return;
        sched_set_current(t);
}
thread_t* thread_find_by_tty(int tty) {
    for (int i = 0; i < thread_count; ++i) {
        if (threads[i] && threads[i]->attached_tty == tty) return threads[i];
    }
    return NULL;
}

void thread_proc_env_free(thread_t *t) {
        if (!t || !t->proc_environ)
                return;
        for (int i = 0; t->proc_environ[i]; i++)
                kfree(t->proc_environ[i]);
        kfree(t->proc_environ);
        t->proc_environ = NULL;
}

void thread_proc_env_set(thread_t *t, const char *const envp[]) {
        if (!t)
                return;
        thread_proc_env_free(t);
        if (!envp || !envp[0])
                return;
        int n = 0;
        while (envp[n])
                n++;
        char **arr = (char **)kmalloc((size_t)(n + 1) * sizeof(char *));
        if (!arr)
                return;
        for (int i = 0; i < n; i++) {
                size_t l = strlen(envp[i]);
                char *s = (char *)kmalloc(l + 1);
                if (!s) {
                        for (int j = 0; j < i; j++)
                                kfree(arr[j]);
                        kfree(arr);
                        return;
                }
                memcpy(s, envp[i], l + 1);
                arr[i] = s;
        }
        arr[n] = NULL;
        t->proc_environ = arr;
}

void thread_proc_env_inherit(thread_t *child, thread_t *parent) {
        if (!child || !parent)
                return;
        thread_proc_exe_set(child, parent->proc_exe);
        thread_proc_env_free(child);
        if (!parent->proc_environ)
                return;
        int n = 0;
        while (n < 512 && parent->proc_environ[n]) {
                const char *e = parent->proc_environ[n];
                uintptr_t eu = (uintptr_t)e;
                if (!e || eu < 0x1000u || eu >= (uintptr_t)MMIO_IDENTITY_LIMIT)
                        break;
                n++;
        }
        if (n == 0)
                return;
        char **arr = (char **)kmalloc((size_t)(n + 1) * sizeof(char *));
        if (!arr)
                return;
        for (int i = 0; i < n; i++) {
                size_t l = strlen(parent->proc_environ[i]);
                char *s = (char *)kmalloc(l + 1);
                if (!s) {
                        for (int j = 0; j < i; j++)
                                kfree(arr[j]);
                        kfree(arr);
                        return;
                }
                memcpy(s, parent->proc_environ[i], l + 1);
                arr[i] = s;
        }
        arr[n] = NULL;
        child->proc_environ = arr;
}

void thread_proc_exe_set(thread_t *t, const char *path) {
        char resolved[4096];
        if (!t)
                return;
        if (!path) {
                t->proc_exe[0] = '\0';
                return;
        }
        /* proc/<pid>/exe names the executable, not the symlink passed to exec.
         * Programs locating adjacent libraries (Firefox's XPCOM glue) rely on
         * the resolved target here. Keep the original on resolution failure. */
        const char *target = path;
        if (fs_resolve_symlink_path(path, resolved, sizeof(resolved)) == 0)
                target = resolved;
        strncpy(t->proc_exe, target, sizeof(t->proc_exe) - 1);
        t->proc_exe[sizeof(t->proc_exe) - 1] = '\0';
}
