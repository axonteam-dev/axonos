/* Run each potentially fatal access in a separate child. */
#include <signal.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int probe(const char *name, int write_access)
{
    pid_t pid = fork();
    int status;
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        if (write_access)
            __asm__ volatile("xor %%rax, %%rax; movb $0x20, (%%rax)"
                             ::: "rax", "memory");
        else
            __asm__ volatile("xor %%rax, %%rax; movb (%%rax), %%al"
                             ::: "rax", "memory");
        _exit(0);
    }
    if (waitpid(pid, &status, 0) != pid) {
        perror("waitpid");
        return 1;
    }
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        printf("NULL_PROBE %s signal=%d %s\n", name, sig,
               sig == SIGSEGV ? "PASS" : "UNEXPECTED");
        return sig != SIGSEGV;
    }
    if (WIFEXITED(status))
        printf("NULL_PROBE %s exited=%d UNEXPECTED\n", name, WEXITSTATUS(status));
    else
        printf("NULL_PROBE %s status=%d UNEXPECTED\n", name, status);
    return 1;
}

int main(void)
{
    int read_result = probe("read", 0);
    int write_result = probe("write", 1);
    return read_result || write_result;
}
