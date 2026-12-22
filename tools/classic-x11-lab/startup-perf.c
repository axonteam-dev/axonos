/* Small guest baseline: process startup versus compressed-file reads. */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t stamp(clockid_t clock)
{
    struct timespec t;
    if (clock_gettime(clock, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 0; i < 5; i++) {
        uint64_t begin = stamp(CLOCK_MONOTONIC);
        pid_t pid = fork();
        int status;
        if (pid < 0) return 1;
        if (!pid) {
            execl("/bin/true", "true", (char *)NULL);
            _exit(127);
        }
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
            WEXITSTATUS(status)) return 2;
        printf("X11_LAB EXEC_TRUE_US sample=%d value=%llu\n", i + 1,
               (unsigned long long)((stamp(CLOCK_MONOTONIC) - begin) / 1000));
    }
    const char *path = argc > 1 ? argv[1] : "/usr/lib/x86_64-linux-gnu/libX11.so.6";
    for (int pass = 0; pass < 2; pass++) {
        char buffer[4096];
        uint64_t bytes = 0, begin = stamp(CLOCK_MONOTONIC);
        uint64_t cpu = stamp(CLOCK_PROCESS_CPUTIME_ID);
        int fd = open(path, O_RDONLY);
        ssize_t got;
        if (fd < 0) return 3;
        while ((got = read(fd, buffer, sizeof(buffer))) > 0) bytes += (uint64_t)got;
        close(fd);
        if (got < 0) return 4;
        uint64_t endcpu = stamp(CLOCK_PROCESS_CPUTIME_ID);
        printf("X11_LAB LIB_READ pass=%d bytes=%llu wall_us=%llu cpu_us=%llu\n",
               pass + 1, (unsigned long long)bytes,
               (unsigned long long)((stamp(CLOCK_MONOTONIC) - begin) / 1000),
               (unsigned long long)(cpu && endcpu >= cpu ? (endcpu - cpu) / 1000 : 0));
    }
    return 0;
}
