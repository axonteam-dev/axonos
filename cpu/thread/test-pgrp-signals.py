#!/usr/bin/env python3
"""Host-test the actual process-group delivery functions under table churn."""
from pathlib import Path
import subprocess
import tempfile

source = Path(__file__).with_name("thread.c").read_text()
start = source.index("void thread_send_sigint_to_pgrp(")
end = source.index("// get thread info by pid", start)
delivery = source[start:end]

program = r"""
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

enum { THREAD_READY, THREAD_RUNNING, THREAD_BLOCKED, THREAD_TERMINATED, THREAD_SLEEPING };
typedef struct {
    int pgid, state;
    uint32_t sleep_until;
    uint64_t pending_signals;
} thread_t;
static thread_t *threads[2];
static int thread_count = 2;
static pthread_mutex_t sched_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int locked;
static void acquire_irqsave(pthread_mutex_t *lock, unsigned long *flags) {
    *flags = 0;
    assert(pthread_mutex_lock(lock) == 0);
    locked = 1;
}
static void release_irqrestore(pthread_mutex_t *lock, unsigned long flags) {
    (void)flags;
    assert(locked);
    locked = 0;
    assert(pthread_mutex_unlock(lock) == 0);
}
static void thread_note_ready_nolock(thread_t *t) {
    assert(locked);
    t->state = THREAD_READY;
}
""" + delivery + r"""
static void *churn(void *arg) {
    (void)arg;
    for (int i = 0; i < 50000; ++i) {
        thread_t *t = malloc(sizeof(*t));
        assert(t);
        *t = (thread_t){.pgid = 7, .state = THREAD_BLOCKED, .sleep_until = 42};
        unsigned long flags;
        acquire_irqsave(&sched_lock, &flags);
        thread_t *old = threads[1];
        threads[1] = t;
        release_irqrestore(&sched_lock, flags);
        free(old);
    }
    return 0;
}
int main(void) {
    thread_t a = {.pgid = 7, .state = THREAD_SLEEPING, .sleep_until = 42};
    thread_t b = {.pgid = 8, .state = THREAD_BLOCKED, .sleep_until = 43};
    threads[0] = &a;
    threads[1] = &b;
    thread_send_sigint_to_pgrp(7);
    assert(a.state == THREAD_READY && !a.sleep_until && a.pending_signals == 2);
    assert(b.state == THREAD_BLOCKED && b.sleep_until == 43 && !b.pending_signals);
    a.state = THREAD_BLOCKED;
    a.sleep_until = 99;
    thread_send_sighup_to_pgrp(7);
    assert(a.state == THREAD_READY && !a.sleep_until && a.pending_signals == 3);
    a.state = THREAD_TERMINATED;
    thread_send_sigint_to_pgrp(7);
    assert(a.state == THREAD_TERMINATED);
    threads[0] = 0;
    threads[1] = 0;
    pthread_t worker;
    assert(pthread_create(&worker, 0, churn, 0) == 0);
    for (int i = 0; i < 50000; ++i) {
        thread_send_sigint_to_pgrp(7);
        thread_send_sighup_to_pgrp(7);
    }
    assert(pthread_join(worker, 0) == 0);
    free(threads[1]);
    return 0;
}
"""
with tempfile.TemporaryDirectory(prefix="axon-pgrp-", dir="/tmp/opencode") as tmp:
    path = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    path.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-pthread", "-fsanitize=address,undefined", str(path),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: process-group delivery and concurrent thread-table churn")
