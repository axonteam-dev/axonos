/* Verify that the terminal line discipline sends VINTR to its foreground job. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static void on_int(int sig) { (void)sig; _exit(42); }

int main(void)
{
    int master, slave, ready[2], status;
    char name[128], byte;
    if (pipe(ready) || openpty(&master, &slave, name, NULL, NULL)) return 1;
    pid_t pid = fork();
    if (pid < 0) return 2;
    if (pid == 0) {
        close(ready[0]);
        close(slave);
        if (setsid() < 0) _exit(3);
        int tty = open(name, O_RDWR);
        if (tty < 0 || tcsetpgrp(tty, getpgrp())) _exit(4);
        struct sigaction action = {0};
        action.sa_handler = on_int;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGINT, &action, NULL)) _exit(5);
        if (write(ready[1], "R", 1) != 1) _exit(6);
        for (;;) pause();
    }
    close(ready[1]);
    close(slave);
    if (read(ready[0], &byte, 1) != 1 || byte != 'R') return 7;
    if (write(master, "\003", 1) != 1) return 8;
    alarm(10);
    if (waitpid(pid, &status, 0) != pid) return 9;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 42) return 10;
    puts("pty VINTR SIGINT: PASS");
    return 0;
}
