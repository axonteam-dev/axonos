/* Check the fail-closed ABI until real user namespaces are implemented. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    int failed = 0;
    long rc = syscall(SYS_clone, (unsigned long)(CLONE_NEWUSER | SIGCHLD),
                      0, 0, 0, 0);
    if (rc == 0)
        _exit(0);
    if (rc > 0) {
        int status;
        (void)waitpid((pid_t)rc, &status, 0);
        puts("USERNS_PROBE clone unexpectedly succeeded");
        failed = 1;
    } else {
        int error = errno;
        printf("USERNS_PROBE clone errno=%d %s\n", error,
               error == EINVAL ? "PASS" : "UNEXPECTED");
        failed |= error != EINVAL;
    }

    rc = syscall(SYS_unshare, CLONE_NEWUSER);
    if (rc == 0) {
        puts("USERNS_PROBE unshare unexpectedly succeeded");
        failed = 1;
    } else {
        int error = errno;
        printf("USERNS_PROBE unshare errno=%d %s\n", error,
               error == EINVAL ? "PASS" : "UNEXPECTED");
        failed |= error != EINVAL;
    }
    return failed;
}
