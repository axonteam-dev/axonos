/* Functional nested alternative-signal-stack regression for Linux and AxonOS. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static unsigned char altstack[65536] __attribute__((aligned(16)));
static volatile sig_atomic_t outer_seen, inner_seen, bad;
static volatile uintptr_t outer_sp, inner_sp;

static void inner(int sig)
{
    volatile unsigned char marker = 0;
    (void)sig;
    inner_sp = (uintptr_t)&marker;
    inner_seen = 1;
}

static void outer(int sig)
{
    volatile unsigned char marker = 0x5a;
    (void)sig;
    outer_sp = (uintptr_t)&marker;
    outer_seen = 1;
    if (kill(getpid(), SIGUSR2) != 0 || !inner_seen || marker != 0x5a)
        bad = 1;
}

int main(void)
{
    stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack), .ss_flags = 0 };
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_ONSTACK;
    if (sigaltstack(&ss, NULL) != 0) return 1;
    action.sa_handler = inner;
    if (sigaction(SIGUSR2, &action, NULL) != 0) return 2;
    action.sa_handler = outer;
    if (sigaction(SIGUSR1, &action, NULL) != 0) return 3;
    if (kill(getpid(), SIGUSR1) != 0) return 4;
    if (!outer_seen || !inner_seen || bad ||
        outer_sp < (uintptr_t)altstack || outer_sp >= (uintptr_t)(altstack + sizeof(altstack)) ||
        inner_sp < (uintptr_t)altstack || inner_sp >= outer_sp) {
        fprintf(stderr, "nested sigaltstack: FAIL outer=%d inner=%d bad=%d outer_sp=%lx inner_sp=%lx\n",
                (int)outer_seen, (int)inner_seen, (int)bad,
                (unsigned long)outer_sp, (unsigned long)inner_sp);
        return 5;
    }
    puts("nested sigaltstack: PASS");
    return 0;
}
