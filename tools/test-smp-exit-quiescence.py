#!/usr/bin/env python3
"""Exercise the final-switch exit publication with a minimal scheduler model."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
thread = (root / "cpu/thread/thread.c").read_text()
dispatch = (root / "syscall/dispatch/syscall_dispatch.c").read_text()
start = thread.index("void thread_schedule_prev_saved(")
end = thread.index("\n}\n", start) + 3
assert dispatch.count("__atomic_store_n(&cur->exit_in_progress, 1, __ATOMIC_RELEASE)") == 2
wait = dispatch[dispatch.index("static int wait4_zombie_waitable(const thread_t *c) {"):
                dispatch.index("static thread_t *wait4_find_thread_zombie")]
assert "__atomic_load_n(&c->exit_in_progress, __ATOMIC_ACQUIRE)" in wait
assert "wait4_zombie_waitable(dead_thread)" in dispatch
process_wait = dispatch[dispatch.index("process_t *live = process_find_child(waiter->process, pid_arg,"):
                        dispatch.index('syscall_restore_live_frame_from_snapshot(waiter, "wait4-process")')]
assert "wait4_block_recheck(waiter, pid_arg)" in process_wait
assert "thread_block(wslot)" not in process_wait
asm = (root / "cpu/thread/context.S").read_text()
assert asm.index("movq 0x80(%r12), %rsp") < asm.index("call thread_schedule_prev_saved")

program = r'''
#include <assert.h>
#include <stdint.h>
enum { THREAD_RUNNING, THREAD_READY, THREAD_BLOCKED, THREAD_SLEEPING, THREAD_TERMINATED };
typedef struct {
    int state, vfork_waiting, waiter_tid, parent_tid, tid;
    uint64_t sched_vruntime, sleep_until;
    unsigned char exit_in_progress;
} thread_t;
static int sched_lock, thread_count, released;
static thread_t *threads[4];
static int thread_vruntime_delta(thread_t *t) { (void)t; return 1; }
static void thread_note_ready_nolock(thread_t *t) { t->state = THREAD_READY; }
static void release(int *lock) { assert(lock == &sched_lock); released++; }
''' + thread[start:end] + r'''
int main(void) {
    thread_t child = { .state=THREAD_TERMINATED, .tid=2, .waiter_tid=1,
                       .parent_tid=3, .exit_in_progress=1 };
    thread_t waiter = { .state=THREAD_BLOCKED, .tid=1, .sleep_until=42 };
    thread_t parent = { .state=THREAD_SLEEPING, .tid=3, .sleep_until=42 };
    thread_t other = { .state=THREAD_BLOCKED, .tid=4 };
    threads[0]=&child; threads[1]=&waiter; threads[2]=&parent; threads[3]=&other;
    thread_count=4;
    thread_schedule_prev_saved(&child);
    assert(!child.exit_in_progress && released == 1);
    assert(waiter.state == THREAD_READY && waiter.sleep_until == 0);
    assert(parent.state == THREAD_READY && parent.sleep_until == 0);
    assert(other.state == THREAD_BLOCKED);
    waiter.state=THREAD_BLOCKED;
    thread_schedule_prev_saved(&child);
    assert(waiter.state == THREAD_BLOCKED && released == 2);
}
'''
with tempfile.TemporaryDirectory(prefix="smp-exit-", dir="/tmp/opencode") as tmp:
    src, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: exiting process is published after switching stacks")
