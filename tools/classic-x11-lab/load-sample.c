/* Two bounded /proc snapshots: process CPU tick deltas, not causal profiling. */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { MAX_TASKS = 512 };
struct task {
    int pid;
    char name[64], state;
    unsigned long long user, system, start;
};
static struct task before[MAX_TASKS], after[MAX_TASKS];

static int snapshot(struct task *out)
{
    DIR *dir = opendir("/proc");
    if (!dir) return -1;
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && count < MAX_TASKS) {
        char *end;
        long pid = strtol(entry->d_name, &end, 10);
        if (*entry->d_name == '\0' || *end != '\0' || pid <= 0 || pid > 2147483647L)
            continue;
        char file[128], line[2048];
        if (snprintf(file, sizeof(file), "/proc/%ld/stat", pid) >= (int)sizeof(file))
            continue;
        FILE *f = fopen(file, "r");
        if (!f) continue;
        char *got = fgets(line, sizeof(line), f);
        fclose(f);
        if (!got) continue;
        char *open = strchr(line, '('), *close = strrchr(line, ')');
        if (!open || !close || close <= open || close[1] != ' ' || close[2] == '\0')
            continue;
        struct task t = {0};
        t.pid = (int)pid;
        size_t n = (size_t)(close - open - 1);
        if (n >= sizeof(t.name)) n = sizeof(t.name) - 1;
        memcpy(t.name, open + 1, n);
        t.name[n] = '\0';
        t.state = close[2];
        char *p = close + 3;
        int ok = 1;
        for (int field = 4; field <= 22; field++) {
            while (*p == ' ') p++;
            if (!*p) { ok = 0; break; }
            errno = 0;
            long long value = strtoll(p, &end, 10);
            if (end == p || errno) { ok = 0; break; }
            if (field == 14) t.user = (unsigned long long)value;
            if (field == 15) t.system = (unsigned long long)value;
            if (field == 22) t.start = (unsigned long long)value;
            p = end;
        }
        if (ok) out[count++] = t;
    }
    closedir(dir);
    return count;
}

static void cpu_line(const char *label)
{
    char line[256];
    FILE *f = fopen("/proc/stat", "r");
    if (f && fgets(line, sizeof(line), f))
        printf("LOAD_SAMPLE %s %s", label, line);
    if (f) fclose(f);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    cpu_line("begin");
    int n = snapshot(before);
    if (n < 0) return 1;
    struct timespec delay = {10, 0};
    while (nanosleep(&delay, &delay)) {
        if (errno != EINTR) return 1;
    }
    int m = snapshot(after);
    cpu_line("end");
    if (m < 0) return 1;
    struct { unsigned long long delta; int index; } top[8] = {{0}};
    int matched = 0;
    for (int j = 0; j < m; j++) {
        for (int i = 0; i < n; i++) {
            if (before[i].pid != after[j].pid || before[i].start != after[j].start)
                continue;
            matched++;
            unsigned long long a = before[i].user + before[i].system;
            unsigned long long b = after[j].user + after[j].system;
            unsigned long long d = b >= a ? b - a : 0;
            for (int k = 0; k < 8; k++) {
                if (d <= top[k].delta) continue;
                for (int x = 7; x > k; x--) top[x] = top[x - 1];
                top[k].delta = d;
                top[k].index = j;
                break;
            }
            break;
        }
    }
    printf("LOAD_SAMPLE tasks_before=%d tasks_after=%d matched=%d requested_sleep_seconds=10\n",
           n, m, matched);
    for (int k = 0; k < 8 && top[k].delta; k++) {
        const struct task *t = &after[top[k].index];
        printf("LOAD_SAMPLE pid=%d name=%s state=%c cpu_ticks=%llu\n",
               t->pid, t->name, t->state, top[k].delta);
    }
    return 0;
}
