#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <fs.h>
#include <procfs.h>
#include <heap.h>
#include <pmm.h>
#include <pagecache.h>
#include <ram_page_pool.h>
#if defined(AXON_EXPERIMENTAL_HIGH_USER_FRAMES) && AXON_EXPERIMENTAL_HIGH_USER_FRAMES
#include <frame.h>
#endif
#include <ext2.h>
#include <stat.h>
#include <spinlock.h>
#include <thread.h>
#include <process.h>
#include <ns.h>
#include <rtc.h>
#include <sysinfo.h>
#include <axonos.h>
#include <smp.h>
#include <usb.h>
#include <scsi.h>
#include <disk.h>
#include <pci.h>
#include <devfs.h>
#include <fbdev.h>
#include <vga.h>
#include <pit.h>
#include <loadavg.h>
#include <exec.h>
#include <user_vma.h>
#include <syscall.h>
#include <kmod.h>
#include <autofs_vfs.h>
#include <utsname_host.h>
#include <keyring.h>
#include <cgroup.h>
#include <crypto_rand.h>

struct procfs_handle {
	int kind; /* 1=root, 2=pid_dir, 3=pid_file, 4=symlink, 5=pid_fd_dir, 6=pid_fd_link, 7=plain, 8=proc_sys_dir, 9=proc_sys_file, 10=bus_root, 11=bus_usb_dir, 12=tty_dir, 13=scsi_dir, 14=net_dir, 15=task_dir, 16=bus_pci_dir, 17=task_tid_dir, 18=pid_link */
	int pid;
	int file_id; /* pid_file: 0=cmdline,1=stat,2=status,3=statm; sys/plain: ids; pid_fd_link: fd number; pid_link: 0=exe,1=self,2=thread-self */
	size_t pos;
	int is_task;
	char *cache;
	size_t cache_len;
};

static struct fs_driver procfs_driver;
static struct fs_driver_ops procfs_ops;
static spinlock_t procfs_lock = { 0 };
static spinlock_t procfs_boot_id_lock = { 0 };
static uint8_t procfs_boot_id[16];
static int procfs_boot_id_ready;

/*
 * Linux boot command line, captured by core/entry/init.c before PID 1 starts.
 * Written once during boot and only read afterwards, so a plain copy is enough.
 */
#define PROCFS_CMDLINE_MAX 1024
static char g_kernel_cmdline[PROCFS_CMDLINE_MAX];

void procfs_set_kernel_cmdline(const char *cmdline, size_t len) {
	if (!cmdline)
		return;
	size_t n = 0;
	while (n < len && n + 1 < sizeof(g_kernel_cmdline) && cmdline[n] && cmdline[n] != '\n' &&
	       cmdline[n] != '\r')
		n++;
	memcpy(g_kernel_cmdline, cmdline, n);
	g_kernel_cmdline[n] = '\0';
}

/* Linux /proc/<pid>: pid is TGID. Resolve process leader, else fall back to tid. */
static thread_t *procfs_thread_by_id(int id) {
    if (id <= 0) return NULL;
    process_t *p = process_find((uint64_t)(unsigned)id);
    if (p && p->leader) {
        if (p->leader->state != THREAD_TERMINATED)
            return p->leader;
        if (p->state == PROCESS_ZOMBIE)
            return p->leader;
    }
    thread_t *t = thread_get(id);
    if (!t || t->ring != 3) return NULL;
    if (t->state == THREAD_TERMINATED) {
        if (!t->process || t->process->state != PROCESS_ZOMBIE)
            return NULL;
    }
    return t;
}

static int procfs_tgid(const thread_t *t) {
    if (!t) return 0;
    if (t->process)
        return (int)t->process->pid;
    return (int)(t->tid ? t->tid : 0);
}

/* True if this thread should appear as /proc/<tgid> (one entry per TGID). */
static int procfs_is_tgid_dir(const thread_t *t) {
    if (!t || t->tid == 0 || t->ring != 3)
        return 0;
    if (t->state == THREAD_TERMINATED) {
        if (!t->process || t->process->state != PROCESS_ZOMBIE)
            return 0;
    }
    if (t->process) {
        if (t->process->leader)
            return t->process->leader == t;
        /* No leader pointer: only the lowest-tid member of the group. */
        int cnt = thread_get_count();
        for (int i = 0; i < cnt; i++) {
            thread_t *o = thread_get_by_index(i);
            if (!o || o->process != t->process)
                continue;
            if (o->tid && o->tid < t->tid)
                return 0;
        }
        return 1;
    }
    /* Orphan ring-3 thread: publish by tid, unless a real process owns that pid. */
    if (process_find((uint64_t)(unsigned)t->tid))
        return 0;
    return 1;
}

static int procfs_append_dirent(char **buf, size_t *len, size_t *cap,
                                const char *name, uint32_t ino, uint8_t ftype) {
    if (!buf || !len || !cap || !name)
        return -1;
    size_t namelen = strlen(name);
    if (namelen == 0 || namelen > 255)
        return -1;
    size_t rec_len = (8 + namelen + 3) & ~3u;
    if (*len + rec_len > *cap) {
        size_t ncap = *cap ? *cap * 2 : 4096;
        while (ncap < *len + rec_len)
            ncap *= 2;
        char *nbuf = (char *)kmalloc(ncap);
        if (!nbuf)
            return -1;
        if (*buf && *len)
            memcpy(nbuf, *buf, *len);
        if (*buf)
            kfree(*buf);
        *buf = nbuf;
        *cap = ncap;
    }
    uint8_t *out = (uint8_t *)(*buf + *len);
    memset(out, 0, rec_len);
    struct ext2_dir_entry de;
    de.inode = ino;
    de.rec_len = (uint16_t)rec_len;
    de.name_len = (uint8_t)namelen;
    de.file_type = ftype;
    memcpy(out, &de, 8);
    memcpy(out + 8, name, namelen);
    *len += rec_len;
    return 0;
}

/* Snapshot /proc root so getdents byte offsets stay stable (no duplicate PIDs). */
static int procfs_build_root_dir(struct procfs_handle *h) {
    if (!h)
        return -1;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    static const char *top[] = {
        "meminfo", "cpuinfo", "uptime", "loadavg", "mounts", "filesystems",
        "stat", "partitions", "devices", "cmdline", "sys", "bus", "tty", "ttydebug", "net", "scsi",
        "keys", "mountinfo", "modules", "fb"
    };
    for (size_t ti = 0; ti < sizeof(top) / sizeof(top[0]); ti++) {
        const char *name = top[ti];
        uint8_t ft = (strcmp(name, "sys") == 0 || strcmp(name, "bus") == 0 ||
                      strcmp(name, "tty") == 0 || strcmp(name, "net") == 0 ||
                      strcmp(name, "scsi") == 0)
                         ? EXT2_FT_DIR
                         : EXT2_FT_REG_FILE;
        if (procfs_append_dirent(&buf, &len, &cap, name,
                                 (uint32_t)(1000 + (uint32_t)ti), ft) != 0) {
            if (buf)
                kfree(buf);
            return -1;
        }
    }

    /* Dedup by TGID — bitmap covers typical userspace pid space. */
    enum { SEEN_MAX = 4096 };
    uint8_t seen[(SEEN_MAX + 7) / 8];
    memset(seen, 0, sizeof(seen));
    int cnt = thread_get_count();
    for (int i = 0; i < cnt; i++) {
        thread_t *t = thread_get_by_index(i);
        if (!procfs_is_tgid_dir(t))
            continue;
        int tgid = procfs_tgid(t);
        if (tgid <= 0)
            continue;
        if (tgid < SEEN_MAX) {
            unsigned bi = (unsigned)tgid;
            if (seen[bi >> 3] & (uint8_t)(1u << (bi & 7)))
                continue;
            seen[bi >> 3] |= (uint8_t)(1u << (bi & 7));
        } else {
            /* Rare high pid: linear check against already-emitted numeric names. */
            char needle[32];
            int nl = snprintf(needle, sizeof(needle), "%d", tgid);
            if (nl <= 0)
                continue;
            int dup = 0;
            size_t off = 0;
            while (off + 8 <= len) {
                struct ext2_dir_entry *de = (struct ext2_dir_entry *)(buf + off);
                if (de->rec_len < 8)
                    break;
                if (de->name_len == (uint8_t)nl &&
                    memcmp(buf + off + 8, needle, (size_t)nl) == 0) {
                    dup = 1;
                    break;
                }
                off += de->rec_len;
            }
            if (dup)
                continue;
        }
        char namebuf[32];
        int nlen = snprintf(namebuf, sizeof(namebuf), "%d", tgid);
        if (nlen <= 0)
            continue;
        if (procfs_append_dirent(&buf, &len, &cap, namebuf,
                                 (uint32_t)((uint32_t)(tgid + 1) & 0xffffffffu),
                                 EXT2_FT_DIR) != 0) {
            if (buf)
                kfree(buf);
            return -1;
        }
    }
    /* Linux exposes /proc/self as a symlink to the current process. */
    if (procfs_append_dirent(&buf, &len, &cap, "self", 0x6E31, EXT2_FT_SYMLINK) != 0) {
        if (buf)
            kfree(buf);
        return -1;
    }
    h->cache = buf;
    h->cache_len = len;
    return 0;
}

/* Open file for /proc/<pid>/fd — process table first (CLONE_THREAD). */
static struct fs_file *procfs_fd_file(thread_t *t, int fd) {
    if (!t || fd < 0 || fd >= THREAD_MAX_FD)
        return NULL;
    if (t->process && t->process->fds[fd])
        return t->process->fds[fd];
    return t->fds[fd];
}

/* Linux /proc/<pid>/fd: only open descriptors, plus "." / "..".
 * Snapshot at open so getdents rewind cannot reset a live cursor and
 * readdir forever (apt ExecFork waits on that before exec of methods/http). */
static int procfs_build_fd_dir(struct procfs_handle *h) {
    if (!h)
        return -1;
    thread_t *t = procfs_thread_by_id(h->pid);
    if (!t)
        return -1;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    if (procfs_append_dirent(&buf, &len, &cap, ".", 1, EXT2_FT_DIR) != 0)
        goto fail;
    if (procfs_append_dirent(&buf, &len, &cap, "..", 2, EXT2_FT_DIR) != 0)
        goto fail;
    for (int i = 0; i < THREAD_MAX_FD; i++) {
        if (!procfs_fd_file(t, i))
            continue;
        char namebuf[16];
        int nlen = snprintf(namebuf, sizeof(namebuf), "%d", i);
        if (nlen <= 0)
            continue;
        if (procfs_append_dirent(&buf, &len, &cap, namebuf,
                                 (uint32_t)(i + 3), EXT2_FT_SYMLINK) != 0)
            goto fail;
    }
    h->cache = buf;
    h->cache_len = len;
    return 0;
fail:
    if (buf)
        kfree(buf);
    return -1;
}

static int procfs_build_ns_dir(struct procfs_handle *h)
{
    if (!h) return -1;
    process_t *p = process_find((uint64_t)(unsigned)h->pid);
    if (!p) return -1;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    for (int type = 0; type < NS_TYPE_COUNT; type++) {
        const char *name = ns_type_name((enum ns_type)type);
        if (procfs_append_dirent(&buf, &len, &cap, name,
                ns_inum(p, (enum ns_type)type), EXT2_FT_SYMLINK) != 0) {
            if (buf) kfree(buf);
            return -1;
        }
    }
    h->cache = buf;
    h->cache_len = len;
    return 0;
}

static void procfs_sanitize_comm(char *comm, size_t cap) {
    if (!comm || cap == 0) return;
    /* Linux get_task_comm / proc_task_name: '(' ')' never appear raw in (comm). */
    for (size_t i = 0; i < cap && comm[i]; i++) {
        if (comm[i] == '(' || comm[i] == ')' || comm[i] == ' ' ||
            comm[i] == '\n' || comm[i] == '\t')
            comm[i] = '_';
    }
    if (!comm[0]) {
        comm[0] = '?';
        if (cap > 1) comm[1] = '\0';
    }
}

/* kind 18 targets: 0=/proc/<pid>/exe, 1=/proc/self, 2=/proc/thread-self.
 * Returns a NUL-terminated link body (caller frees) or NULL when the target
 * does not exist (Linux: /proc/<kernel-thread>/exe readlink -> ENOENT). */
static char *procfs_pid_link_target(struct procfs_handle *h) {
    if (!h) return NULL;
    if (h->file_id != 0) {
        char b[32];
        int n = snprintf(b, sizeof(b), "/proc/%d", h->pid);
        if (n <= 0 || (size_t)n >= sizeof(b)) return NULL;
        char *s = (char *)kmalloc((size_t)n + 1);
        if (!s) return NULL;
        memcpy(s, b, (size_t)n + 1);
        return s;
    }
    thread_t *t = procfs_thread_by_id(h->pid);
    if (!t || !t->proc_exe[0]) return NULL;
    size_t n = strlen(t->proc_exe);
    char *s = (char *)kmalloc(n + 1);
    if (!s) return NULL;
    memcpy(s, t->proc_exe, n + 1);
    return s;
}

static size_t procfs_link_target_len(struct procfs_handle *h) {
    char *t = procfs_pid_link_target(h);
    if (!t) return 0;
    size_t n = strlen(t);
    kfree(t);
    return n;
}

static ssize_t procfs_show_cmdline(char *buf, size_t size, void *priv) {
    int pid = (int)(uintptr_t)priv;
    if (!buf || size == 0) return 0;
    thread_t *t = procfs_thread_by_id(pid);
    if (!t) {
        /* Empty cmdline is OK; never leave parsers with garbage. */
        if (size > 0) buf[0] = '\0';
        return (size > 0) ? 1 : 0;
    }
    char comm[sizeof(t->name)];
    memcpy(comm, t->name, sizeof(comm));
    comm[sizeof(comm) - 1] = '\0';
    size_t len = strlen(comm);
    if (len + 1 > size) len = (size > 0) ? (size - 1) : 0;
    memcpy(buf, comm, len);
    if (len < size) buf[len++] = '\0';
    return (ssize_t)len;
}

/* Unified cgroup hierarchy: one membership line per process, e.g. 0::/. */
static ssize_t procfs_show_cgroup(char *buf, size_t size, int pid) {
    if (!buf || !size) return 0;
    thread_t *t = procfs_thread_by_id(pid);
    if (!t) return -1;
    process_t *p = t->process ? t->process : process_find((uint64_t)(unsigned)pid);
    int n = cgroup_show_path(p, buf, size);
    if (n < 0) return -1;
    return (ssize_t)((size_t)n < size ? (size_t)n : size);
}

static ssize_t procfs_show_oom_score_adj(char *buf, size_t size, int pid) {
	process_t *p = process_find((uint64_t)(unsigned)pid);
	if (!buf || size == 0 || !p)
		return -1;
	return snprintf(buf, size, "%d\n", p->oom_score_adj);
}

/* Linux /proc/<pid>/environ: NUL-separated KEY=val from execve envp.
 * OpenRC init.sh compares md5sum of two VAR=… reads to detect a live /proc. */
static ssize_t procfs_show_environ(char *buf, size_t size, void *priv) {
    int pid = (int)(uintptr_t)priv;
    size_t w = 0;
    if (!buf || size == 0)
        return 0;
    thread_t *t = procfs_thread_by_id(pid);
    if (!t || !t->proc_environ) {
        buf[0] = '\0';
        return 1;
    }
    for (int i = 0; t->proc_environ[i] && w < size; i++) {
        const char *e = t->proc_environ[i];
        size_t l = strlen(e) + 1; /* include NUL */
        if (w + l > size)
            l = size - w;
        memcpy(buf + w, e, l);
        w += l;
    }
    if (w == 0) {
        buf[0] = '\0';
        return 1;
    }
    return (ssize_t)w;
}

static char procfs_state_char(const thread_t *t) {
    if (!t) return 'Z';
    switch (t->state) {
        case THREAD_RUNNING:
        case THREAD_READY: return 'R';
        case THREAD_BLOCKED:
        case THREAD_SLEEPING: return 'S';
        case THREAD_TERMINATED: return 'Z';
        default: return 'S';
    }
}

struct procfs_proc_mem {
    uint64_t vsize_bytes;
    unsigned long size_pages;
    unsigned long rss_pages;
    unsigned long data_pages;
    unsigned long stack_pages;
};

static unsigned long procfs_bytes_to_pages(uint64_t bytes) {
    return (unsigned long)((bytes + 4095ull) / 4096ull);
}

static void procfs_calc_proc_mem(thread_t *t, struct procfs_proc_mem *m) {
    memset(m, 0, sizeof(*m));
    if (!t)
        return;

    uint64_t vma_bytes = (uint64_t)user_vma_total_size_for_mm(t);
    uint64_t bytes = vma_bytes;
    uint64_t data_bytes = 0;
    if (t->user_brk_cur > t->user_brk_base)
        data_bytes = (uint64_t)(t->user_brk_cur - t->user_brk_base);

    uint64_t stack_bytes = 0;
    if (t->user_stack_limit > t->user_stack_base)
        stack_bytes = t->user_stack_limit - t->user_stack_base;
    else if (t->ring == 3)
        stack_bytes = USER_STACK_SIZE;

    uint64_t tls_bytes = (t->ring == 3 && t->user_fs_base != 0) ? USER_TLS_SIZE : 0;
    bytes += data_bytes + stack_bytes + tls_bytes;
    if (bytes == 0 && t->ring == 3)
        bytes = 16ull * 4096ull;

    uint64_t rss_bytes = 0;
    if (t->ring == 3) {
        uint64_t resident_vma = vma_bytes;
        if (resident_vma > (4ull * 1024ull * 1024ull))
            resident_vma = 4ull * 1024ull * 1024ull;
        uint64_t resident_stack = stack_bytes;
        if (resident_stack > (256ull * 1024ull))
            resident_stack = 256ull * 1024ull;
        uint64_t resident_tls = tls_bytes ? (64ull * 1024ull) : 0;
        rss_bytes = resident_vma + data_bytes + resident_stack + resident_tls;
        if (rss_bytes < 16ull * 1024ull)
            rss_bytes = 16ull * 1024ull;
        if (rss_bytes > bytes)
            rss_bytes = bytes;
    }

    m->vsize_bytes = bytes;
    m->size_pages = procfs_bytes_to_pages(bytes);
    m->rss_pages = procfs_bytes_to_pages(rss_bytes);
    m->data_pages = procfs_bytes_to_pages(data_bytes + tls_bytes);
    m->stack_pages = procfs_bytes_to_pages(stack_bytes);
}

static uint64_t procfs_sum_unique_user_rss_kb(void) {
    /* Covers the whole thread table (MAX_THREADS=512); beyond that the
     * remaining mms are counted per-thread (best-effort overcount). */
    void *seen_mm[512];
    int seen_count = 0;
    uint64_t rss_kb = 0;
    int n = thread_get_count();

    for (int i = 0; i < n; i++) {
        thread_t *t = thread_get_by_index(i);
        if (!t || t->ring != 3 || t->state == THREAD_TERMINATED)
            continue;

        void *key = t->mm ? (void *)t->mm : (void *)t;
        int seen = 0;
        for (int j = 0; j < seen_count; j++) {
            if (seen_mm[j] == key) {
                seen = 1;
                break;
            }
        }
        if (seen)
            continue;
        if (seen_count < (int)(sizeof(seen_mm) / sizeof(seen_mm[0])))
            seen_mm[seen_count++] = key;

        struct procfs_proc_mem mem;
        procfs_calc_proc_mem(t, &mem);
        rss_kb += ((uint64_t)mem.rss_pages * 4096ull) / 1024ull;
    }

    return rss_kb;
}

static ssize_t procfs_show_stat(char *buf, size_t size, void *priv) {
    struct procfs_handle *h = (struct procfs_handle *)priv;
    int pid = h ? h->pid : 0;
    if (!buf || size == 0) return 0;
    thread_t *t = h && h->is_task ? thread_get(pid) : procfs_thread_by_id(pid);
    /*
     * BusyBox ps does strchr(buf, ')') then *p = 0 with no NULL check.
     * An empty / missing-paren line → #PF at cr2=0. Always emit Linux form.
     */
    if (!t) {
        int written = snprintf(buf, size,
            "%d (unknown) Z 0 0 0 0 0 "
            "0 0 0 0 0 0 0 0 0 "
            "0 0 0 0 0 0 0 "
            "0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 "
            "0 0 0 0 0 0 0 0 0 0 0 0 0\n",
            pid);
        if (written < 0) return 0;
        size_t w = (size_t)written;
        if (w > size) w = size;
        return (ssize_t)w;
    }
    char comm[sizeof(t->name)];
    memcpy(comm, t->name, sizeof(comm));
    comm[sizeof(comm) - 1] = '\0';
    {
        char *slash = strrchr(comm, '/');
        if (slash && slash[1]) memmove(comm, slash + 1, strlen(slash + 1) + 1);
        if (strlen(comm) > 15) comm[15] = '\0';
        procfs_sanitize_comm(comm, sizeof(comm));
    }
    int ppid = t->process ? (int)process_ppid(t) :
               (t->parent_tid >= 0 ? t->parent_tid : 0);
    int pgrp = (t->pgid >= 0) ? t->pgid : (int)t->tid;
    int sid = (t->sid >= 0) ? t->sid : pgrp;
    int tty_nr = 0;
    int tpgid = pgrp;
    int prio = 20 + t->nice;
    if (prio < 1) prio = 1;
    if (prio > 39) prio = 39;
    uint64_t hz = pit_get_frequency();
    if (hz == 0) hz = 1000;
    /* /proc/<pid>/stat expects USER_HZ units (typically 100). */
    uint64_t utime = 0;
    uint64_t stime = 0;
    if (t->process && h && !h->is_task) {
        /* Linux: /proc/<tgid>/stat utime/stime are thread-group totals. */
        int cnt = thread_get_count();
        for (int i = 0; i < cnt; i++) {
            thread_t *th = thread_get_by_index(i);
            if (!th || th->process != t->process) continue;
            utime += (th->utime_ticks * 100ull) / hz;
            stime += (th->stime_ticks * 100ull) / hz;
        }
    } else {
        utime = (t->utime_ticks * 100ull) / hz;
        stime = (t->stime_ticks * 100ull) / hz;
    }
    uint64_t starttime = (t->start_ticks * 100ull) / hz;
    struct procfs_proc_mem mem;
    procfs_calc_proc_mem(t, &mem);
    int written = snprintf(
        buf, size,
        "%d (%s) %c %d %d %d %d %d "
        "%u %llu %llu %llu %llu %llu %llu %lld %lld "
        "%d %d %d %d %llu %llu %lu "
        "%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu "
        "%d %d %llu %llu %lld %llu %llu %llu %llu %llu %llu %llu %d\n",
        h && h->is_task ? pid : procfs_tgid(t), comm, procfs_state_char(t), ppid, pgrp, sid, tty_nr, tpgid,
        0u,
        0ull, 0ull, 0ull, 0ull,
        (unsigned long long)utime,
        (unsigned long long)stime,
        0ll, 0ll,
        prio, t->nice,
        (t->process && h && !h->is_task) ? ({ int _n=0, _c=thread_get_count(); for(int _i=0;_i<_c;_i++){ thread_t *_th=thread_get_by_index(_i); if(_th && _th->process==t->process) _n++; } _n; }) : 1, 0,
        (unsigned long long)starttime,
        (unsigned long long)mem.vsize_bytes,
        mem.rss_pages,
        ~0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull,
        17, 0,
        0ull, 0ull, 0ll,
        0ull, 0ull,
        (unsigned long long)t->user_brk_base,
        0ull, 0ull, 0ull, 0ull, 0
    );
    if (written < 0) return 0;
    /* Truncation must not drop the closing ')' or BusyBox ps #PF's. */
    if ((size_t)written >= size || !strchr(buf, ')')) {
        int stub = snprintf(buf, size, "%d (%s) %c %d 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 "
            "0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
            h && h->is_task ? pid : procfs_tgid(t), comm[0] ? comm : "?", procfs_state_char(t), ppid);
        if (stub < 0) return 0;
        written = stub;
    }
    size_t w = (size_t)written;
    if (w > size) w = size;
    return (ssize_t)w;
}

static ssize_t procfs_show_status(char *buf, size_t size, void *priv) {
    struct procfs_handle *h = (struct procfs_handle *)priv;
    int pid = h ? h->pid : 0;
    if (!buf || size == 0) return 0;
    thread_t *t = h && h->is_task ? thread_get(pid) : procfs_thread_by_id(pid);
    if (!t) return 0;
    char comm[sizeof(t->name)];
    memcpy(comm, t->name, sizeof(comm));
    comm[sizeof(comm) - 1] = '\0';
    {
        char *slash = strrchr(comm, '/');
        if (slash && slash[1]) memmove(comm, slash + 1, strlen(slash + 1) + 1);
        if (strlen(comm) > 15) comm[15] = '\0';
        procfs_sanitize_comm(comm, sizeof(comm));
    }
    int ppid = t->process ? (int)process_ppid(t) :
               (t->parent_tid >= 0 ? t->parent_tid : 0);
    int pgrp = (t->pgid >= 0) ? t->pgid : (int)t->tid;
    int sid = (t->sid >= 0) ? t->sid : pgrp;
    process_t *process = t->process;
    struct procfs_proc_mem mem;
    procfs_calc_proc_mem(t, &mem);
    unsigned long vm_size_kb = (unsigned long)(mem.vsize_bytes / 1024ull);
    unsigned long vm_rss_kb = (unsigned long)(((uint64_t)mem.rss_pages * 4096ull) / 1024ull);
    unsigned long vm_data_kb = (unsigned long)(((uint64_t)mem.data_pages * 4096ull) / 1024ull);
    unsigned long vm_stk_kb = (unsigned long)(((uint64_t)mem.stack_pages * 4096ull) / 1024ull);
    int written = snprintf(
        buf, size,
        "Name:\t%s\n"
        "State:\t%c\n"
        "Tgid:\t%d\n"
        "Pid:\t%d\n"
        "PPid:\t%d\n"
        "VmPeak:\t%lu kB\n"
        "VmSize:\t%lu kB\n"
        "VmRSS:\t%lu kB\n"
        "VmData:\t%lu kB\n"
        "VmStk:\t%lu kB\n"
        "Uid:\t%u\t%u\t%u\t%u\n"
        "Gid:\t%u\t%u\t%u\t%u\n"
        "CapInh:\t%016llx\n"
        "CapPrm:\t%016llx\n"
        "CapEff:\t%016llx\n"
        "CapBnd:\t%016llx\n"
        "CapAmb:\t%016llx\n"
        "NoNewPrivs:\t%u\n"
        "Seccomp:\t%u\n"
        "Threads:\t1\n"
        "NSpgid:\t%d\n"
        "NSsid:\t%d\n"
        "NSpid:\t%u\n",
        comm, procfs_state_char(t), procfs_tgid(t), h && h->is_task ? pid : procfs_tgid(t), ppid,
        vm_size_kb, vm_size_kb, vm_rss_kb, vm_data_kb, vm_stk_kb,
        (unsigned)t->uid, (unsigned)t->euid, (unsigned)t->suid, (unsigned)t->euid,
        (unsigned)t->gid, (unsigned)t->egid, (unsigned)t->sgid, (unsigned)t->egid,
        (unsigned long long)(process ? process->cap_inheritable : 0),
        (unsigned long long)(process ? process->cap_permitted : (t->euid == 0 ? PROCESS_CAP_MASK : 0)),
        (unsigned long long)(process ? process->cap_effective : (t->euid == 0 ? PROCESS_CAP_MASK : 0)),
        (unsigned long long)(process ? process->capability_bounding : (t->euid == 0 ? PROCESS_CAP_MASK : 0)),
        (unsigned long long)(process ? process->cap_ambient : 0),
        (unsigned)(process ? process->no_new_privs : 0),
        (unsigned)(process ? process->seccomp_mode : 0),
        pgrp, sid, (unsigned)(process ? ns_pid_local(process) : (uint32_t)pid)
    );
    if (written < 0) return 0;
    size_t w = (size_t)written;
    if (w > size) w = size;
    return (ssize_t)w;
}

/* Snapshot the calling process's VMAs at open, so short reads retain offsets.
 * Until procfs has ptrace access checks, do not expose another process's maps. */
static int procfs_self_maps(struct procfs_handle *h, int pid) {
    thread_t *t = thread_get_current_user();
    if (!t || !t->mm || procfs_tgid(t) != pid)
        return -1;
    uintptr_t cursor = 0, start, end;
    size_t capacity = 0;
    int kind, prot;
    struct fs_file *backing;
    uint64_t offset;
    while (user_vma_lookup_after(t, cursor, &start, &end, &kind, &prot,
                                 &backing, &offset) == 0) {
        const char *path = backing && backing->path ? backing->path : "";
        if (!backing && start < t->user_stack_limit && end >= t->user_stack_limit)
            path = "[stack]";
        size_t needed = h->cache_len + strlen(path) + 128;
        if (needed > capacity) {
            size_t next = capacity ? capacity * 2 : 4096;
            if (next < needed) next = needed;
            char *grown = krealloc(h->cache, next);
            if (!grown) {
                if (backing) fs_file_free(backing);
                return -1;
            }
            h->cache = grown;
            capacity = next;
        }
        int shared = kind == USER_VMA_KIND_SHM || kind == USER_VMA_KIND_SHM_ANON;
        int n = snprintf(h->cache + h->cache_len, capacity - h->cache_len,
                         "%08llx-%08llx %c%c%c%c %08llx 00:00 0 %s\n",
                         (unsigned long long)start, (unsigned long long)end,
                         prot & 1 ? 'r' : '-', prot & 2 ? 'w' : '-',
                         prot & 4 ? 'x' : '-', shared ? 's' : 'p',
                         (unsigned long long)offset, path);
        if (backing) fs_file_free(backing);
        if (end <= cursor || n <= 0 || (size_t)n >= capacity - h->cache_len)
            return -1;
        h->cache_len += (size_t)n;
        cursor = end;
    }
    return 0;
}

static ssize_t procfs_show_statm(char *buf, size_t size, void *priv) {
    int pid = (int)(uintptr_t)priv;
    if (!buf || size == 0) return 0;
    thread_t *t = procfs_thread_by_id(pid);
    if (!t) return 0;
    struct procfs_proc_mem mem;
    procfs_calc_proc_mem(t, &mem);
    /* size resident shared text lib data dt (pages) */
    int written = snprintf(buf, size, "%lu %lu 0 0 0 %lu 0\n",
                           mem.size_pages, mem.rss_pages, mem.data_pages);
    if (written < 0) return 0;
    size_t w = (size_t)written;
    if (w > size) w = size;
    return (ssize_t)w;
}

static ssize_t procfs_show_meminfo(char *buf, size_t size, void *priv) {
	(void)priv;
	if (!buf || size == 0) return 0;
	int mb = sysinfo_ram_mb();
	if (mb < 0) mb = 0;
	uint64_t total64 = (uint64_t)(unsigned)mb * 1024u;
	uint64_t user_rss_kb = procfs_sum_unique_user_rss_kb();
	uint64_t heap_kb = heap_used_bytes() / 1024u;
	uint64_t cached_kb = (uint64_t)pagecache_cached_pages() * 4u;
	uint64_t free64;
	uint64_t available64;
	/* Firmware-reported RAM is not necessarily managed: MMIO holes, boot
	 * reservations and address-space limits can exclude substantial ranges.
	 * Report actual allocator capacity/free space instead of inventing free
	 * memory from installed RAM minus a capped heap estimate. */
	if (pmm_ready()) {
		total64 = (uint64_t)pmm_total_pages() * 4u + heap_total_bytes() / 1024u;
		available64 = (uint64_t)pmm_free_pages() * 4u;
		free64 = available64 + heap_free_bytes() / 1024u;
#if defined(AXON_EXPERIMENTAL_DIRECT_MAP) && AXON_EXPERIMENTAL_DIRECT_MAP
		uint64_t high_free_kb = (uint64_t)ramfs_high_page_free_pages() * 4u;
		total64 += (uint64_t)ramfs_high_page_total_pages() * 4u;
		free64 += high_free_kb;
#endif
#if defined(AXON_EXPERIMENTAL_HIGH_USER_FRAMES) && AXON_EXPERIMENTAL_HIGH_USER_FRAMES
		if (smp_single_cpu_execution()) {
			available64 += high_free_kb;
			uint64_t slot_kb = (uint64_t)frame_free_slots() * 4u;
			if (available64 > slot_kb)
				available64 = slot_kb;
		}
#endif
	} else {
		if (heap_total_bytes())
			total64 = heap_total_bytes() / 1024u;
		free64 = heap_free_bytes() / 1024u;
		available64 = free64;
	}
	if (free64 > total64) free64 = total64;
	if (available64 > free64) available64 = free64;
	int written = snprintf(buf, size,
		"MemTotal:       %llu kB\n"
		"MemFree:        %llu kB\n"
		"MemAvailable:   %llu kB\n"
		"Buffers:          0 kB\n"
		"Cached:        %llu kB\n"
		"SwapCached:       0 kB\n"
		"Active:        %llu kB\n"
		"Inactive:         0 kB\n"
		"Shmem:            0 kB\n"
		"Slab:          %llu kB\n"
		"SReclaimable:     0 kB\n"
		"SUnreclaim:    %llu kB\n"
		"KernelStack:      0 kB\n"
		"PageTables:       0 kB\n"
		"SwapTotal:        0 kB\n"
		"SwapFree:         0 kB\n",
		(unsigned long long)total64, (unsigned long long)free64,
		(unsigned long long)available64,
		(unsigned long long)cached_kb,
		(unsigned long long)user_rss_kb,
		(unsigned long long)heap_kb,
		(unsigned long long)heap_kb);
	if (written < 0) return 0;
	size_t w = (size_t)written;
	if (w > size) w = size;
	return (ssize_t)w;
}

/* Kernel snprintf has no floating-point; use fixed-point text. */
static void procfs_fmt_centiseconds(uint64_t ms_whole, char *out, size_t cap) {
	uint64_t sec = ms_whole / 1000ull;
	unsigned cent = (unsigned)((ms_whole % 1000ull) * 100ull / 1000ull);
	if (cent > 99u) cent = 99u;
	snprintf(out, cap, "%llu.%02u", (unsigned long long)sec, cent);
}

static void procfs_fmt_load_scaled(unsigned long scaled, char *out, size_t cap) {
	unsigned long whole = scaled / 65536ul;
	unsigned long cent = (scaled % 65536ul) * 100ul / 65536ul;
	if (cent > 99ul) cent = 99ul;
	snprintf(out, cap, "%lu.%02lu", whole, cent);
}

static ssize_t procfs_show_uptime(char *buf, size_t size, void *priv) {
	(void)priv;
	if (!buf || size == 0) return 0;
	uint64_t ms = (uint64_t)pit_get_time_ms();
	char up[32];
	procfs_fmt_centiseconds(ms, up, sizeof(up));
	int written = snprintf(buf, size, "%s 0.00\n", up);
	if (written < 0) return 0;
	size_t w = (size_t)written;
	if (w > size) w = size;
	return (ssize_t)w;
}

/* Linux /proc/loadavg — busybox uptime uses this for "load average" */
static ssize_t procfs_show_loadavg(char *buf, size_t size, void *priv) {
	(void)priv;
	if (!buf || size == 0) return 0;
	unsigned long av[3];
	loadavg_get_user(av);
	char s1[24], s2[24], s3[24];
	procfs_fmt_load_scaled(av[0], s1, sizeof(s1));
	procfs_fmt_load_scaled(av[1], s2, sizeof(s2));
	procfs_fmt_load_scaled(av[2], s3, sizeof(s3));
	int run = thread_runnable_nonidle_count();
	if (run < 0)
		run = 0;
	int nthr = thread_get_count();
	if (nthr < 1)
		nthr = 1;
	int written = snprintf(buf, size, "%s %s %s %d/%d %d\n", s1, s2, s3, run, nthr, nthr);
	if (written < 0) return 0;
	size_t w = (size_t)written;
	if (w > size) w = size;
	return (ssize_t)w;
}

/* Minimal /proc/stat — nproc and some tools count cpu0..cpuN-1 lines */
static ssize_t procfs_show_kernel_stat(char *buf, size_t size, void *priv) {
	(void)priv;
	if (!buf || size == 0) return 0;
	int n = smp_cpu_count();
	if (n < 1)
		n = 1;
	uint64_t user = 0, nice = 0, system = 0, idle = 0;
	thread_cpu_times_user_hz(&user, &nice, &system, &idle);
	/* Linux btime: seconds since Epoch at boot. CMOS→unix is optional; 0 is valid. */
	uint64_t btime = 0;
	size_t w = 0;
	int wr = snprintf(buf + w, (w < size) ? (size - w) : 0,
			  "cpu  %llu %llu %llu %llu 0 0 0 0 0 0\n",
			  (unsigned long long)user,
			  (unsigned long long)nice,
			  (unsigned long long)system,
			  (unsigned long long)idle);
	if (wr < 0) return 0;
	w += (size_t)wr;
	for (int i = 0; i < n && w < size; i++) {
		uint64_t cu = 0, cn = 0, cs = 0, ci = 0;
		thread_cpu_times_user_hz_cpu(i, &cu, &cn, &cs, &ci);
		wr = snprintf(buf + w, (w < size) ? (size - w) : 0,
			      "cpu%d %llu %llu %llu %llu 0 0 0 0 0 0\n", i,
			      (unsigned long long)cu,
			      (unsigned long long)cn,
			      (unsigned long long)cs,
			      (unsigned long long)ci);
		if (wr < 0)
			break;
		w += (size_t)wr;
	}
	/* Always emit the trailer htop/glibc expect — even if cpu lines filled the buf. */
	{
		char trailer[160];
		int tl = snprintf(trailer, sizeof(trailer),
				  "intr 0\nctxt 0\nbtime %llu\nprocesses %d\nprocs_running %d\nprocs_blocked 0\n",
				  (unsigned long long)btime,
				  thread_get_count(), thread_runnable_nonidle_count());
		if (tl > 0) {
			size_t need = (size_t)tl;
			if (w + need > size) {
				/* Prefer keeping btime over the last per-cpu lines. */
				if (need < size) {
					w = size - need;
					memcpy(buf + w, trailer, need);
					w = size;
				}
			} else {
				memcpy(buf + w, trailer, need);
				w += need;
			}
		}
	}
	if (w > size)
		w = size;
	return (ssize_t)w;
}

static ssize_t procfs_show_partitions(char *buf, size_t size, void *priv) {
	(void)priv;
	if (!buf || size == 0) return 0;
	/* Linux-like /proc/partitions format (minimal). */
	size_t w = 0;
	w += (size_t)snprintf(buf + w, (w < size) ? (size - w) : 0, "major minor  #blocks  name\n");
	int n = devfs_block_count();
	for (int i = 0; i < n; i++) {
		char name[64];
		int did = -1;
		uint32_t sectors = 0;
		if (devfs_block_get(i, name, sizeof(name), &did, &sectors) != 0) continue;
		int is_sd = (name[0] == 's' && name[1] == 'd' && name[2] >= 'a' && name[2] <= 'z');
		int is_sr = (name[0] == 's' && name[1] == 'r' && name[2] >= '0' && name[2] <= '9');
		int is_nvme = (strncmp(name, "nvme", 4) == 0);
		if (!is_sd && !is_sr && !is_nvme) continue;
		/* blocks in 1K units like Linux: sectors * 512 / 1024 == sectors/2 */
		uint32_t blocks = sectors / 2;
		int major = 8;
		int minor = 0;
		if (is_sd) {
			int disk = name[2] - 'a';
			int part = 0;
			if (name[3] >= '1' && name[3] <= '9')
				part = name[3] - '0';
			major = DISK_MAJOR_SD;
			minor = disk * 16 + part;
		} else if (is_sr) {
			major = DISK_MAJOR_SR;
			minor = 0;
			for (int k = 2; name[k] >= '0' && name[k] <= '9'; k++)
				minor = minor * 10 + (name[k] - '0');
		} else {
			/* NVMe: Linux uses major 259; minor encoding is complex — report 259:0+i. */
			major = 259;
			minor = i;
		}
		int written = snprintf(buf + w, (w < size) ? (size - w) : 0,
							   "%5d %5d %8u %s\n", major, minor, (unsigned)blocks, name);
		if (written < 0) break;
		w += (size_t)written;
		if (w >= size) { w = size; break; }
	}
	return (ssize_t)w;
}

static ssize_t procfs_show_devices(char *buf, size_t size, void *priv)
{
	int has_sd = 0, has_sr = 0, has_nvme = 0;
	size_t written = 0;
	int count;

	(void)priv;
	if (!buf || size == 0)
		return 0;

	count = devfs_block_count();
	for (int i = 0; i < count; i++) {
		char name[64];
		if (devfs_block_get(i, name, sizeof(name), NULL, NULL) != 0)
			continue;
		if (name[0] == 's' && name[1] == 'd' &&
		    name[2] >= 'a' && name[2] <= 'z')
			has_sd = 1;
		else if (name[0] == 's' && name[1] == 'r' &&
			 name[2] >= '0' && name[2] <= '9')
			has_sr = 1;
		else if (strncmp(name, "nvme", 4) == 0)
			has_nvme = 1;
	}

	int n = snprintf(buf, size, "Character devices:\n\nBlock devices:\n");
	if (n < 0)
		return -1;
	written = (size_t)n < size ? (size_t)n : size;
	if (written == size)
		return (ssize_t)written;

	const struct {
		int present;
		unsigned major;
		const char *name;
	} block_devices[] = {
		{ has_sd, DISK_MAJOR_SD, "sd" },
		{ has_sr, DISK_MAJOR_SR, "sr" },
		{ has_nvme, 259, "nvme" }
	};
	for (size_t i = 0; i < sizeof(block_devices) / sizeof(block_devices[0]); i++) {
		if (!block_devices[i].present)
			continue;
		n = snprintf(buf + written, size - written, "%4u %s\n",
			     block_devices[i].major, block_devices[i].name);
		if (n < 0)
			return -1;
		if ((size_t)n >= size - written)
			return (ssize_t)size;
		written += (size_t)n;
	}
	return (ssize_t)written;
}

/* Map internal driver names to Linux /proc/mounts fstype strings. */
static const char *procfs_mount_fstype(const char *drv_name, int is_root) {
    if (is_root)
        return (drv_name && (strcmp(drv_name, "overlay") == 0 ||
                            strcmp(drv_name, "overlayfs") == 0))
            ? "overlay" : (drv_name ? drv_name : "rootfs");
    if (!drv_name)
        return "unknown";
    if (strcmp(drv_name, "procfs") == 0)
        return "proc";
    if (strcmp(drv_name, "devfs") == 0)
        return "devtmpfs";
    if (strcmp(drv_name, "sysfs") == 0)
        return "sysfs";
    if (strcmp(drv_name, "ramfs") == 0)
        return "ramfs";
    return drv_name;
}

/* Linux-like /proc/mounts backed by VFS mount table */
static ssize_t procfs_show_mounts(char *buf, size_t size, void *priv) {
    (void)priv;
    if (!buf || size == 0) return 0;
    size_t w = 0;
    int n = fs_mount_count();
    int have_root = 0;
    for (int i = 0; i < n; i++) {
        char mpath[64];
        char drv[32];
        char source[256];
        if (fs_mount_get(i, mpath, sizeof(mpath), drv, sizeof(drv)) != 0) continue;
        if (fs_mount_get_source(i, source, sizeof(source)) != 0)
            source[0] = '\0';
        int is_root = (mpath[0] == '/' && mpath[1] == '\0');
        if (is_root)
            have_root = 1;
        const char *fstype = procfs_mount_fstype(drv, is_root);
        /* Linux: source mountpoint fstype options dump pass */
        /*
         * Do not call the actual root mount "rootfs". BusyBox intentionally
         * skips Linux's transient rootfs entry, then cannot resolve "/" or
         * any of its subdirectories for df(1). The AxonOS root is the real
         * overlay mount, so expose it as such.
         */
        const char *src = source[0] ? source : fstype;
        int wr = snprintf(buf + w, (w < size) ? (size - w) : 0,
                          "%s %s %s %s,relatime 0 0\n",
                          src, mpath, fstype,
                          fs_mount_is_readonly(mpath) ? "ro" : "rw");
        if (wr < 0) break;
        w += (size_t)wr;
        if (w >= size) { w = size; break; }
    }
    /* BusyBox mount(1) requires a "/" line in /proc/mounts. */
    if (!have_root && w < size) {
        int wr = snprintf(buf + w, size - w, "overlay / overlay rw,relatime 0 0\n");
        if (wr > 0)
            w += (size_t)wr;
    }
    if (w > size)
        w = size;
    return (ssize_t)w;
}

/* Linux /proc/mountinfo backed by the same VFS mount table.  Static mount ids,
 * major:minor 0:0 for pseudo filesystems so lsblk does not chase block devices. */
static ssize_t procfs_show_mountinfo(char *buf, size_t size, void *priv) {
    (void)priv;
    if (!buf || size == 0) return 0;
    size_t w = 0;
    int n = fs_mount_count();
    int have_root = 0;
    for (int i = 0; i < n; i++) {
        char mpath[64];
        char drv[32];
        char source[256];
        if (fs_mount_get(i, mpath, sizeof(mpath), drv, sizeof(drv)) != 0) continue;
        if (fs_mount_get_source(i, source, sizeof(source)) != 0)
            source[0] = '\0';
        int is_root = (mpath[0] == '/' && mpath[1] == '\0');
        if (is_root)
            have_root = 1;
        const char *fstype = procfs_mount_fstype(drv, is_root);
        int id = i + 1;
        int parent_id = 1;
        int wr = snprintf(buf + w, (w < size) ? (size - w) : 0,
                          "%d %d 0:0 / %s %s,relatime shared:1 - %s %s rw,relatime\n",
                          id, parent_id, mpath,
                          fs_mount_is_readonly(mpath) ? "ro" : "rw",
                          fstype, source[0] ? source : fstype);
        if (wr < 0) break;
        w += (size_t)wr;
        if (w >= size) { w = size; break; }
    }
    if (!have_root && w < size) {
        int wr = snprintf(buf + w, size - w,
                          "%d 1 0:0 / / rw,relatime shared:1 - overlay overlay rw,relatime\n",
                          n + 1);
        if (wr > 0)
            w += (size_t)wr;
    }
    if (w > size)
        w = size;
    return (ssize_t)w;
}

/* Linux /proc/modules — live list of loaded ELF modules. */
static ssize_t procfs_show_modules(char *buf, size_t size, void *priv) {
    (void)priv;
    return (ssize_t)kmod_show_modules(buf, size);
}
static ssize_t procfs_show_filesystems(char *buf, size_t size, void *priv) {
    (void)priv;
    if (!buf || size == 0) return 0;
    static const char text[] =
        "nodev\tsysfs\n"
        "nodev\tproc\n"
         "nodev\tdevtmpfs\n"
         "nodev\ttmpfs\n"
         "nodev\tramfs\n"
         "nodev\tcgroup2\n"
        /* ext2 omitted: no on-disk mount yet (BusyBox auto-probe). */
        "\tminix\n"
        "\tvfat\n"
        "\tmsdos\n";
    size_t len = sizeof(text) - 1;
    if (len > size) len = size;
    memcpy(buf, text, len);
#if defined(AUTOFS_CONTROL_DEVICE) && AUTOFS_CONTROL_DEVICE
    if (axon_autofs_vfs_is_registered() && len < size) {
        static const char autofs[] = "nodev\tautofs\n";
        size_t n = sizeof(autofs) - 1;
        if (n > size - len) n = size - len;
        memcpy(buf + len, autofs, n);
        len += n;
    }
#endif
    return (ssize_t)len;
}

/* Linux-like /proc/scsi/scsi: Host, Channel, Id, Lun, Type, Vendor, Model, Rev */
static ssize_t procfs_show_scsi(char *buf, size_t size, void *priv) {
	(void)priv;
	if (!buf || size == 0) return 0;
	size_t w = 0;
	int n = scsi_lun_count();
	for (int i = 0; i < n; i++) {
		char vendor[32], product[32], revision[16], devname[16];
		uint32_t sectors;
		int disk_id, pdt = 0;
		if (scsi_lun_get_info(i, vendor, sizeof(vendor), product, sizeof(product),
		                      revision, sizeof(revision), &sectors, &disk_id,
		                      devname, sizeof(devname), &pdt) != 0)
			continue;
		uint32_t size_mb = sectors / 2048;
		const char *type = (pdt == SCSI_PDT_CDROM) ? "CD-ROM          " : "Direct-Access   ";
		int written = snprintf(buf + w, (w < size) ? (size - w) : 0,
			"Host: scsi Channel: 00 Id: %02d Lun: 00\n  Vendor: %-8s Model: %-16s Rev: %-4s\n  Type:   %s ANSI SCSI revision: 05\n  /dev/%s: %u sectors (%u MiB)\n",
			disk_id, vendor, product, revision, type, devname, (unsigned)sectors, size_mb);
		if (written < 0) break;
		w += (size_t)written;
		if (w >= size) { w = size; break; }
	}
	if (n == 0)
		w += (size_t)snprintf(buf + w, (w < size) ? (size - w) : 0, "(no SCSI disks)\n");
	return (ssize_t)w;
}

/* Linux /proc/bus/pci/devices (legacy alias: /proc/pci) */
static ssize_t procfs_show_pci(char *buf, size_t size, void *priv) {
	(void)priv;
	return pci_show_proc_devices(buf, size);
}

/* CPU info */
static ssize_t procfs_show_cpuinfo(char *buf, size_t size, void *priv) {
	(void)priv;
	if (!buf || size == 0) return 0;
	int ncpu = smp_cpu_count();
	if (ncpu < 1)
		ncpu = 1;
	const char *model = sysinfo_cpu_name();
	size_t w = 0;
	for (int i = 0; i < ncpu && w < size; i++) {
		int written = snprintf(buf + w, (w < size) ? (size - w) : 0,
			"processor\t: %d\n"
			"model name\t: %s\n"
			"cpu cores\t: %d\n",
			i, model ? model : "Unknown", ncpu);
		if (written < 0)
			break;
		w += (size_t)written;
		if (w >= size) {
			w = size;
			break;
		}
		if (i + 1 < ncpu && w + 1 < size)
			buf[w++] = '\n';
	}
	return (ssize_t)w;
}

/* /proc/sys knobs backed by real kernel state (no dummy tunables). */
enum {
	SYSCTL_HOSTNAME = 20,
	SYSCTL_DOMAINNAME = 21,
	SYSCTL_OSTYPE = 22,
	SYSCTL_OSRELEASE = 23,
	SYSCTL_VERSION = 24,
	SYSCTL_PID_MAX = 25,
	SYSCTL_BOOT_ID = 26,
	SYSCTL_FILE_MAX = 30,
	SYSCTL_NR_OPEN = 31,
};

#define PROC_PID_MAX 512 /* matches cpu/thread/thread.c MAX_THREADS */

static ssize_t procfs_sysctl_show(int file_id, char *buf, size_t size) {
	char tmp[128];
	size_t len = 0;
	if (!buf || size == 0) return 0;
	switch (file_id) {
	case SYSCTL_HOSTNAME:
		len = (size_t)snprintf(tmp, sizeof(tmp), "%s\n", uts_hostname_get());
		break;
	case SYSCTL_DOMAINNAME:
		len = (size_t)snprintf(tmp, sizeof(tmp), "%s\n", uts_domainname_get());
		break;
	case SYSCTL_OSTYPE:
		len = (size_t)snprintf(tmp, sizeof(tmp), "Linux\n");
		break;
	case SYSCTL_OSRELEASE:
		len = (size_t)snprintf(tmp, sizeof(tmp), "%s-%s\n", OS_VERSION, OS_NAME);
		break;
	case SYSCTL_VERSION:
		len = (size_t)snprintf(tmp, sizeof(tmp), "%s\n", OS_BUILD_VERSION);
		break;
	case SYSCTL_PID_MAX:
		len = (size_t)snprintf(tmp, sizeof(tmp), "%d\n", PROC_PID_MAX);
		break;
	case SYSCTL_BOOT_ID: {
		unsigned long flags = 0;
		acquire_irqsave(&procfs_boot_id_lock, &flags);
		if (!procfs_boot_id_ready) {
			crypto_rand_bytes(procfs_boot_id, sizeof(procfs_boot_id));
			procfs_boot_id[6] = (procfs_boot_id[6] & 0x0fu) | 0x40u;
			procfs_boot_id[8] = (procfs_boot_id[8] & 0x3fu) | 0x80u;
			procfs_boot_id_ready = 1;
		}
		len = (size_t)snprintf(tmp, sizeof(tmp),
			"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
			procfs_boot_id[0], procfs_boot_id[1], procfs_boot_id[2], procfs_boot_id[3],
			procfs_boot_id[4], procfs_boot_id[5], procfs_boot_id[6], procfs_boot_id[7],
			procfs_boot_id[8], procfs_boot_id[9], procfs_boot_id[10], procfs_boot_id[11],
			procfs_boot_id[12], procfs_boot_id[13], procfs_boot_id[14], procfs_boot_id[15]);
		release_irqrestore(&procfs_boot_id_lock, flags);
		break;
	}
	case SYSCTL_FILE_MAX:
		len = (size_t)snprintf(tmp, sizeof(tmp), "%llu\n", (unsigned long long)fs_file_max_get());
		break;
	case SYSCTL_NR_OPEN:
		len = (size_t)snprintf(tmp, sizeof(tmp), "%u\n", fs_nr_open_get());
		break;
	default:
		return -1;
	}
	if (len > sizeof(tmp)) len = sizeof(tmp);
	if (len > size) len = size;
	memcpy(buf, tmp, len);
	return (ssize_t)len;
}

static ssize_t procfs_write(struct fs_file *file, const void *buf, size_t size, size_t offset) {
	if (!file || !file->driver_private || !buf) return -1;
	struct procfs_handle *h = (struct procfs_handle*)file->driver_private;
	if (!h) return -1;
	if (h->kind == 3 && h->file_id == 6) {
		thread_t *ct = thread_get_current_user();
		if (!ct) ct = thread_current();
		process_t *target = process_find((uint64_t)(unsigned)h->pid);
		if (!target || target->state != PROCESS_ALIVE) return -3; /* ESRCH */
		if (!ct || (ct->euid != 0 && ct->process != target)) return -13; /* EACCES */
		char text[16];
		if (size == 0 || size >= sizeof(text)) return -22; /* EINVAL */
		memcpy(text, buf, size);
		text[size] = '\0';
		size_t i = 0;
		while (text[i] == ' ' || text[i] == '\t' || text[i] == '\n') i++;
		int sign = 1;
		if (text[i] == '-' || text[i] == '+') {
			if (text[i++] == '-') sign = -1;
		}
		if (text[i] < '0' || text[i] > '9') return -22;
		int value = 0;
		while (text[i] >= '0' && text[i] <= '9') {
			value = value * 10 + (text[i++] - '0');
			if (value > 1000) return -22;
		}
		while (text[i] == ' ' || text[i] == '\t' || text[i] == '\n') i++;
		if (text[i] != '\0') return -22;
		target->oom_score_adj = value * sign;
		(void)offset;
		return (ssize_t)size;
	}
	if (h->kind == 9 && (h->file_id == SYSCTL_FILE_MAX || h->file_id == SYSCTL_NR_OPEN)) {
		thread_t *ct = thread_current();
		if (!ct || ct->euid != 0) return -13; /* EACCES */
		const uint8_t *bytes = buf;
		size_t i = 0;
		uint64_t value = 0;
		while (i < size && (bytes[i] == ' ' || bytes[i] == '\t' || bytes[i] == '\n')) i++;
		if (i == size || bytes[i] < '0' || bytes[i] > '9') return -22;
		while (i < size && bytes[i] >= '0' && bytes[i] <= '9') {
			uint64_t digit = bytes[i++] - '0';
			if (value > (UINT64_MAX - digit) / 10) return -22;
			value = value * 10 + digit;
		}
		while (i < size && (bytes[i] == ' ' || bytes[i] == '\t' || bytes[i] == '\n')) i++;
		if (i != size) return -22;
		int rc = h->file_id == SYSCTL_FILE_MAX ? fs_file_max_set(value) : fs_nr_open_set(value);
		return rc < 0 ? rc : (ssize_t)size;
	}
	if (h->kind == 9 && (h->file_id == SYSCTL_HOSTNAME || h->file_id == SYSCTL_DOMAINNAME)) {
		thread_t *ct = thread_current();
		if (!ct || ct->euid != 0) return -1;
		(void)offset;
		if (h->file_id == SYSCTL_HOSTNAME) {
			if (uts_hostname_set((const char *)buf, size) != 0) return -1;
		} else {
			if (uts_domainname_set((const char *)buf, size) != 0) return -1;
		}
		return (ssize_t)size;
	}
	if (h->kind == 7 && h->file_id == 60) {
		/* Linux proc_ops.write: ppos is ignored; errno comes from store. */
		(void)offset;
		return procfs_net_store_dhcp((const char *)buf, size);
	}
	return -1;
}

/* /proc/keys — Linux-style listing of keyring keys. Reentrant: the buffer is
 * per-call (arg), not a shared global, so two CPUs reading /proc/keys cannot
 * tear each other's output (and keyring_walk serializes against key mutations). */
struct keys_buf { char *buf; size_t cap; size_t used; };

static void keys_walk_cb(void *arg, uint32_t serial, int type, uint32_t uid,
                         uint32_t gid, uint32_t perms,
                         const char *desc, size_t desc_len) {
    struct keys_buf *kb = (struct keys_buf *)arg;
    if (!kb || !kb->buf) return;
    const char *tn = (type == KEY_TYPE_KEYRING) ? "keyring" :
                     (type == KEY_TYPE_ASYMMETRIC) ? "asymmetric" : "user";
    /* format similar to /proc/keys */
    int n = snprintf(kb->buf + kb->used,
                     (kb->used < kb->cap) ? (kb->cap - kb->used) : 0,
                     "%08x %d %s %d %d %08x %.*s\n",
                     serial, 1, tn, uid, gid, perms, (int)desc_len, desc);
    if (n > 0) kb->used += (size_t)n;
    if (kb->used > kb->cap) kb->used = kb->cap;
}

ssize_t procfs_show_keys(char *buf, size_t size) {
    if (!buf || size == 0) return 0;
    struct keys_buf kb;
    kb.buf = buf;
    kb.cap = size;
    kb.used = 0;
    keyring_walk(keys_walk_cb, &kb);
    return (ssize_t)kb.used;
}

/* Linux /proc/fb lists registered framebuffers as "<index> <name>\n".
 * fbdev publishes the same name through FBIOGET_FSCREENINFO and sysfs. */
static ssize_t procfs_show_fb(char *buf, size_t cap) {
    static const char line[] = "0 axonfb\n";
    if (!buf || !cap || !fbdev_is_active())
        return 0;
    size_t n = sizeof(line) - 1;
    if (n > cap)
        n = cap;
    memcpy(buf, line, n);
    return (ssize_t)n;
}

/* Generate /proc plain-file body for file_id (meminfo/stat/mounts/...). */
static ssize_t procfs_generate_plain(int file_id, char *buf, size_t cap) {
	if (!buf || cap == 0) return 0;
	if (file_id == 10) return procfs_show_meminfo(buf, cap, NULL);
	if (file_id == 11) return procfs_show_uptime(buf, cap, NULL);
	if (file_id == 12) return procfs_show_cpuinfo(buf, cap, NULL);
	if (file_id == 13) return procfs_show_partitions(buf, cap, NULL);
	if (file_id == 64) return procfs_show_devices(buf, cap, NULL);
	if (file_id == 14) return procfs_show_loadavg(buf, cap, NULL);
	if (file_id == 15) return procfs_show_kernel_stat(buf, cap, NULL);
	if (file_id == 16) return procfs_show_mounts(buf, cap, NULL);
	if (file_id == 17) return procfs_show_filesystems(buf, cap, NULL);
	if (file_id == 19) return procfs_show_mountinfo(buf, cap, NULL);
	if (file_id == 18) {
		/* Linux /proc/cmdline — trailing newline required. */
		const char *s = g_kernel_cmdline[0]
		                ? g_kernel_cmdline
		                : "BOOT_IMAGE=axonos";
		size_t n = strlen(s);
		if (n + 1 > cap) n = cap - 1;
		memcpy(buf, s, n);
		buf[n] = '\n';
		return (ssize_t)(n + 1);
	}
	if (file_id == 40) return procfs_show_scsi(buf, cap, NULL);
	if (file_id == 41 || file_id == 42) return procfs_show_pci(buf, cap, NULL);
	if (file_id == 30) return usb_proc_bus_devices_show(buf, cap, NULL);
	if (file_id == 31) return devfs_tty_debug_dump(buf, cap);
	if (file_id == 50) return procfs_net_snap_tcp(buf, cap);
	if (file_id == 51) return procfs_net_snap_udp(buf, cap);
	if (file_id == 52) return procfs_net_snap_tcp6(buf, cap);
	if (file_id == 53) return procfs_net_snap_udp6(buf, cap);
	if (file_id == 54) return procfs_net_snap_raw(buf, cap);
	if (file_id == 55) return procfs_net_snap_raw6(buf, cap);
	if (file_id == 56) return procfs_net_snap_unix(buf, cap);
	if (file_id == 57) return procfs_net_snap_arp(buf, cap);
	if (file_id == 58) return procfs_net_snap_dev(buf, cap);
	if (file_id == 59) return procfs_net_snap_route(buf, cap);
	if (file_id == 60) return procfs_net_snap_dhcp(buf, cap);
	if (file_id == 61) return procfs_show_keys(buf, cap);
	if (file_id == 62) return procfs_show_modules(buf, cap, NULL);
	if (file_id == 63) return procfs_show_fb(buf, cap);
	return 0;
}

/* Snapshot plain /proc file at open (or lazily on first read).  Cache build is
 * serialized by procfs_lock: the same fs_file may be shared (dup) across CPUs,
 * and a concurrent first-read could otherwise double-allocate/torn-fill (T22). */
static void procfs_fill_kind7_cache(struct procfs_handle *h, struct fs_file *f) {
	if (!h || !f || h->kind != 7 || h->cache)
		return;
	size_t cap = 4096;
	if (h->file_id >= 50 && h->file_id <= 56)
		cap = 65536;
	else if (h->file_id == 15)
		cap = 8192; /* cpu + cpu0..N + btime trailer */
	unsigned long irqf;
	acquire_irqsave(&procfs_lock, &irqf);
	/* Re-check under the lock: another CPU may have just filled it. */
	if (!h->cache) {
		h->cache = (char *)kmalloc(cap);
		if (h->cache) {
			ssize_t full = procfs_generate_plain(h->file_id, h->cache, cap);
			if (full > 0) {
				f->size = (size_t)full;
				h->cache_len = f->size;
			} else {
				/* Keep empty snapshot (len 0) so read returns EOF, not "missing". */
				h->cache_len = 0;
				f->size = 0;
			}
		}
	}
	release_irqrestore(&procfs_lock, irqf);
}

static int procfs_create(const char *path, struct fs_file **out_file) {
    (void)path; (void)out_file;
    return -1;
}

static int procfs_open(const char *path, struct fs_file **out_file) {
    if (!path || !out_file) return -1;
    char npath[512];
    strncpy(npath, path, sizeof(npath) - 1);
    npath[sizeof(npath) - 1] = '\0';
    size_t nlen = strlen(npath);
    while (nlen > 5 && npath[nlen - 1] == '/') {
        npath[nlen - 1] = '\0';
        nlen--;
    }
    path = npath;
    if (!(strcmp(path, "/proc") == 0 || strncmp(path, "/proc/", 6) == 0)) return -1;
    int rc = -1;
    struct fs_file *f = NULL;
    char *pp = NULL;
    struct procfs_handle *h = NULL;

    /* allocate fs_file early */
    f = (struct fs_file*)kmalloc(sizeof(struct fs_file));
    if (!f) return -1;
    memset(f, 0, sizeof(*f));
    pp = (char*)kmalloc(strlen(path) + 1);
    if (!pp) { kfree(f); return -1; }
    memcpy(pp, path, strlen(path) + 1);
    f->path = pp;
    f->fs_private = procfs_driver.driver_data;

    /* prepare handle */
    h = (struct procfs_handle*)kmalloc(sizeof(struct procfs_handle));
    if (!h) { kfree(pp); kfree(f); return -1; }
    memset(h, 0, sizeof(*h));

    /* Determine type */
    if (strcmp(path, "/proc") == 0) {
        h->kind = 1; /* root */
        f->type = FS_TYPE_DIR;
        f->size = 0;
        if (procfs_build_root_dir(h) == 0)
            f->size = h->cache_len;
    } else {
		/* parse /proc/<id>[/name...] */
		const char *p = path + 6; /* after "/proc/" */
		const char *slash = strchr(p, '/');
		size_t first_len = slash ? (size_t)(slash - p) : strlen(p);
		if (first_len == 0) { kfree(h); kfree(pp); kfree(f); return -1; }
		/* handle 'self' — Linux uses TGID, not tid. pid != tid after
		 * process_create (next_pid vs thread id), so looking up tid in
		 * process_find() missed /proc/self/fd and apt hung in readdir. */
		int pid = -1;
		int self_link = 0; /* bare /proc/self (or thread-self) is a symlink */
		if (first_len == 4 && strncmp(p, "self", 4) == 0) {
			thread_t *ct = thread_get_current_user();
			if (!ct) ct = thread_current();
			pid = procfs_tgid(ct);
			if (pid <= 0)
				pid = ct ? (int)ct->tid : -1;
			if (!slash)
				self_link = 1;
		} else if (first_len == 11 && strncmp(p, "thread-self", 11) == 0) {
			thread_t *ct = thread_get_current_user();
			if (!ct) ct = thread_current();
			pid = procfs_tgid(ct);
			if (pid <= 0)
				pid = ct ? (int)ct->tid : -1;
			if (!slash)
				self_link = 2;
		} else {
			/* numeric pid? */
			char tmp[32];
			if (first_len >= sizeof(tmp)) { kfree(h); kfree(pp); kfree(f); return -1; }
			memcpy(tmp, p, first_len); tmp[first_len] = '\0';
			int ok = 1;
			for (size_t i = 0; i < first_len; i++) if (tmp[i] < '0' || tmp[i] > '9') { ok = 0; break; }
			/* pid space is <= PROC_PID_MAX (512); anything longer is attacker
			 * garbage that atoi() would wrap into a valid-looking small pid. */
			if (ok && first_len > 6)
				ok = 0;
			if (ok) pid = atoi(tmp);
		}
		/* special subtree: /proc/sys/... */
        if (first_len == 3 && strncmp(p, "sys", 3) == 0) {
			if (!slash) {
				h->kind = 8; h->file_id = 0; f->type = FS_TYPE_DIR; f->size = 0;
				f->driver_private = h;
				*out_file = f;
				return 0;
			} else {
				const char *q = slash + 1;
				const char *slash2 = strchr(q, '/');
				size_t qlen = slash2 ? (size_t)(slash2 - q) : strlen(q);
				if (qlen == 0) { kfree(h); kfree(pp); kfree(f); return -1; }
				if (qlen == 6 && strncmp(q, "kernel", 6) == 0) {
					if (!slash2) {
						h->kind = 8; h->file_id = 1; f->type = FS_TYPE_DIR; f->size = 0;
						f->driver_private = h;
						*out_file = f;
						return 0;
					}
					const char *name = slash2 + 1;
					int fid = -1;
					if (strcmp(name, "random") == 0) {
						h->kind = 8; h->file_id = 3; f->type = FS_TYPE_DIR; f->size = 0;
						f->driver_private = h;
						*out_file = f;
						return 0;
					}
					if (strcmp(name, "random/boot_id") == 0) fid = SYSCTL_BOOT_ID;
					else if (strcmp(name, "hostname") == 0) fid = SYSCTL_HOSTNAME;
					else if (strcmp(name, "domainname") == 0) fid = SYSCTL_DOMAINNAME;
					else if (strcmp(name, "ostype") == 0) fid = SYSCTL_OSTYPE;
					else if (strcmp(name, "osrelease") == 0) fid = SYSCTL_OSRELEASE;
					else if (strcmp(name, "version") == 0) fid = SYSCTL_VERSION;
					else if (strcmp(name, "pid_max") == 0) fid = SYSCTL_PID_MAX;
					if (fid >= 0) {
						char tmp[128];
						ssize_t sl = procfs_sysctl_show(fid, tmp, sizeof(tmp));
						h->kind = 9; h->file_id = fid; f->type = FS_TYPE_REG;
						f->size = (sl > 0) ? (size_t)sl : 0;
						f->driver_private = h;
						*out_file = f;
						return 0;
					}
				} else if (qlen == 2 && strncmp(q, "fs", 2) == 0) {
					if (!slash2) {
						h->kind = 8; h->file_id = 2; f->type = FS_TYPE_DIR; f->size = 0;
						f->driver_private = h;
						*out_file = f;
						return 0;
					}
					const char *name = slash2 + 1;
					if (strcmp(name, "file-max") == 0 || strcmp(name, "nr_open") == 0) {
						char tmp[64];
						int fid = strcmp(name, "file-max") == 0 ? SYSCTL_FILE_MAX : SYSCTL_NR_OPEN;
						ssize_t sl = procfs_sysctl_show(fid, tmp, sizeof(tmp));
						h->kind = 9; h->file_id = fid; f->type = FS_TYPE_REG;
						f->size = (sl > 0) ? (size_t)sl : 0;
						f->driver_private = h;
						*out_file = f;
						return 0;
					}
				}
				kfree(h); kfree(pp); kfree(f); return -1;
			}
		}
		/* top-level file: /proc/partitions (file_id 13 — 12 is cpuinfo) */
		if (first_len == 10 && strncmp(p, "partitions", 10) == 0) {
			h->kind = 7;
			h->file_id = 13;
			f->type = FS_TYPE_REG;
			f->size = 0;
			f->driver_private = h;
			procfs_fill_kind7_cache(h, f);
			*out_file = f;
			return 0;
		}
		if (first_len == 7 && strncmp(p, "devices", 7) == 0) {
			h->kind = 7;
			h->file_id = 64;
			f->type = FS_TYPE_REG;
			f->size = 0;
			f->driver_private = h;
			procfs_fill_kind7_cache(h, f);
			*out_file = f;
			return 0;
		}
		/* /proc/scsi (directory) and /proc/scsi/scsi (file) */
		if (first_len == 4 && strncmp(p, "scsi", 4) == 0) {
			if (!slash) {
				h->kind = 13;
				f->type = FS_TYPE_DIR;
				f->size = 0;
				f->driver_private = h;
				*out_file = f;
				return 0;
			}
			if (strcmp(slash + 1, "scsi") == 0) {
				h->kind = 7;
				h->file_id = 40;
				f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
			kfree(h); kfree(pp); kfree(f); return -1;
		}
		/* if path is exactly /proc/<something> and something is not a pid -> special files like /proc/meminfo or directories like sys/bus */
		if (!slash) {
			/* Could be pid dir or top-level file like meminfo/uptime */
			/* Check for meminfo/uptime */
			if (first_len == 2 && strncmp(p, "fb", 2) == 0) {
				h->kind = 7; f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				h->file_id = 63;
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
			if (first_len == 7 && strncmp(p, "meminfo", 7) == 0) {
				h->kind = 7; f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				h->file_id = 10; /* meminfo */
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
			if (first_len == 6 && strncmp(p, "uptime", 6) == 0) {
				h->kind = 7; f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				h->file_id = 11; /* uptime */
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
			if (first_len == 7 && strncmp(p, "cpuinfo", 7) == 0) {
				h->kind = 7; f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				h->file_id = 12; /* cpuinfo */
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
			if (first_len == 3 && strncmp(p, "pci", 3) == 0) {
				h->kind = 7; f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				h->file_id = 41; /* pci */
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
			if (first_len == 7 && strncmp(p, "loadavg", 7) == 0) {
				h->kind = 7; f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				h->file_id = 14; /* loadavg */
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
            if (first_len == 6 && strncmp(p, "mounts", 6) == 0) {
                h->kind = 7; f->type = FS_TYPE_REG;
                f->size = 0;
                f->driver_private = h;
                h->file_id = 16; /* mounts */
                procfs_fill_kind7_cache(h, f);
                *out_file = f;
                return 0;
            }
            if (first_len == 9 && strncmp(p, "mountinfo", 9) == 0) {
                h->kind = 7; f->type = FS_TYPE_REG;
                f->size = 0;
                f->driver_private = h;
                h->file_id = 19; /* mountinfo */
                procfs_fill_kind7_cache(h, f);
                *out_file = f;
                return 0;
            }
            if (first_len == 7 && strncmp(p, "modules", 7) == 0) {
                h->kind = 7; f->type = FS_TYPE_REG;
                f->size = 0;
                f->driver_private = h;
                h->file_id = 62; /* modules */
                procfs_fill_kind7_cache(h, f);
                *out_file = f;
                return 0;
            }
            if (first_len == 11 && strncmp(p, "filesystems", 11) == 0) {
                h->kind = 7; f->type = FS_TYPE_REG;
                f->size = 0;
                f->driver_private = h;
                h->file_id = 17; /* filesystems */
                procfs_fill_kind7_cache(h, f);
                *out_file = f;
                return 0;
            }
			if (first_len == 4 && strncmp(p, "keys", 4) == 0) {
				h->kind = 7; f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				h->file_id = 61; /* keys */
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
			if (first_len == 7 && strncmp(p, "cmdline", 7) == 0) {
				h->kind = 7; f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				h->file_id = 18; /* kernel cmdline */
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
			if (first_len == 4 && strncmp(p, "stat", 4) == 0) {
				h->kind = 7; f->type = FS_TYPE_REG;
				f->size = 0;
				f->driver_private = h;
				h->file_id = 15; /* kernel stat (cpu lines) */
				procfs_fill_kind7_cache(h, f);
				*out_file = f;
				return 0;
			}
			if (first_len == 3 && strncmp(p, "sys", 3) == 0) {
				/* /proc/sys root directory (fallback; primary path is above) */
				h->kind = 8; h->file_id = 0; f->type = FS_TYPE_DIR; f->size = 0;
				f->driver_private = h;
				*out_file = f;
				return 0;
			}
            if (first_len == 3 && strncmp(p, "tty", 3) == 0) {
                /* /proc/tty root directory (minimal) */
                h->kind = 12; f->type = FS_TYPE_DIR; f->size = 0;
                f->driver_private = h;
                *out_file = f;
                return 0;
            }
            if (first_len == 8 && strncmp(p, "ttydebug", 8) == 0) {
                h->kind = 7; h->file_id = 31; f->type = FS_TYPE_REG; f->size = 4096;
                f->driver_private = h;
                *out_file = f;
                return 0;
            }
            if (first_len == 3 && strncmp(p, "bus", 3) == 0) {
                /* /proc/bus root directory */
                h->kind = 10; f->type = FS_TYPE_DIR; f->size = 0;
                f->driver_private = h;
                *out_file = f;
                return 0;
            }
            if (first_len == 3 && strncmp(p, "net", 3) == 0) {
                /* /proc/net — netstat, ss */
                h->kind = 14; f->type = FS_TYPE_DIR; f->size = 0;
                f->driver_private = h;
                *out_file = f;
                return 0;
            }
			if (pid < 0) { kfree(h); kfree(pp); kfree(f); return -1; }
			if (self_link) {
				/* Linux: readlink("/proc/self") == "/proc/<tgid>" */
				h->kind = 18;
				h->pid = pid;
				h->file_id = self_link;
				f->type = FS_TYPE_REG;
				f->size = procfs_link_target_len(h);
				f->driver_private = h;
				*out_file = f;
				return 0;
			}
			/* pid directory */
			h->kind = 2;
			h->pid = pid;
			f->type = FS_TYPE_DIR;
			f->size = 0;
		} else {
			/* deeper paths: could be /proc/<pid>/cmdline, /proc/<pid>/stat, /proc/<pid>/fd, /proc/<pid>/fd/<n> */
            const char *rest = slash + 1;
            if (strcmp(rest, "ns") == 0) {
                h->kind = 19;
                h->pid = pid;
                f->type = FS_TYPE_DIR;
                f->size = 0;
                (void)procfs_build_ns_dir(h);
                f->size = h->cache_len;
                f->driver_private = h;
                *out_file = f;
                return 0;
            }
            /* /proc/bus/... */
            if (first_len == 3 && strncmp(p, "bus", 3) == 0) {
                if (strncmp(rest, "usb", 3) == 0 && (rest[3] == '\0' || rest[3] == '/')) {
                    if (rest[3] == '\0') {
                        h->kind = 11; f->type = FS_TYPE_DIR; f->size = 0;
                        f->driver_private = h;
                        *out_file = f;
                        return 0;
                    }
                    const char *rest2 = rest + 4; /* after usb/ */
                    if (strncmp(rest2, "devices", 7) == 0 && rest2[7] == '\0') {
                        h->kind = 7; h->file_id = 30; f->type = FS_TYPE_REG; f->size = 0;
                        f->driver_private = h;
                        *out_file = f;
                        return 0;
                    }
                }
                if (strncmp(rest, "pci", 3) == 0 && (rest[3] == '\0' || rest[3] == '/')) {
                    if (rest[3] == '\0') {
                        h->kind = 16; f->type = FS_TYPE_DIR; f->size = 0;
                        f->driver_private = h;
                        *out_file = f;
                        return 0;
                    }
                    const char *rest2 = rest + 4; /* after pci/ */
                    if (strncmp(rest2, "devices", 7) == 0 && rest2[7] == '\0') {
                        h->kind = 7; h->file_id = 42; f->type = FS_TYPE_REG; f->size = 0;
                        f->driver_private = h;
                        *out_file = f;
                        return 0;
                    }
                }
                kfree(h); kfree(pp); kfree(f); return -1;
            }
            /* /proc/tty/... */
            if (first_len == 3 && strncmp(p, "tty", 3) == 0) {
                if (strcmp(rest, "drivers") == 0) {
                    h->kind = 7; h->file_id = 31; f->type = FS_TYPE_REG; f->size = 4096;
                    f->driver_private = h;
                    *out_file = f;
                    return 0;
                }
                if (*rest == '\0') {
                    h->kind = 12; f->type = FS_TYPE_DIR; f->size = 0;
                    f->driver_private = h;
                    *out_file = f;
                    return 0;
                }
                kfree(h); kfree(pp); kfree(f); return -1;
            }
            /* /proc/net/{tcp,udp,...} */
            if (first_len == 3 && strncmp(p, "net", 3) == 0) {
                if (strchr(rest, '/')) { kfree(h); kfree(pp); kfree(f); return -1; }
                int fid = -1;
                if (strcmp(rest, "tcp") == 0) fid = 50;
                else if (strcmp(rest, "udp") == 0) fid = 51;
                else if (strcmp(rest, "tcp6") == 0) fid = 52;
                else if (strcmp(rest, "udp6") == 0) fid = 53;
                else if (strcmp(rest, "raw") == 0) fid = 54;
                else if (strcmp(rest, "raw6") == 0) fid = 55;
                else if (strcmp(rest, "unix") == 0) fid = 56;
                else if (strcmp(rest, "arp") == 0) fid = 57;
                else if (strcmp(rest, "dev") == 0) fid = 58;
                else if (strcmp(rest, "route") == 0) fid = 59;
                else if (strcmp(rest, "dhcp") == 0) fid = 60;
                if (fid >= 0) {
                    h->kind = 7;
                    h->file_id = fid;
                    f->type = FS_TYPE_REG;
                    f->size = 65536;
                    f->driver_private = h;
                    *out_file = f;
                    return 0;
                }
                kfree(h); kfree(pp); kfree(f); return -1;
            }
			if (pid < 0) { kfree(h); kfree(pp); kfree(f); return -1; }
			/* check for fd directory */
			if (strncmp(rest, "task", 4) == 0 && (rest[4] == '\0' || rest[4] == '/')) {
				if (rest[4] == '\0') {
					h->kind = 15;
					h->pid = pid;
					f->type = FS_TYPE_DIR;
					f->size = 0;
				} else {
					const char *tidp = rest + 5;
					char tmp[32];
					size_t tl = strlen(tidp);
					if (tl == 0 || tl >= sizeof(tmp)) {
						kfree(h); kfree(pp); kfree(f); return -1;
					}
					memcpy(tmp, tidp, tl);
					tmp[tl] = '\0';
					char *slash3 = strchr(tmp, '/');
					int tid = -1;
					if (slash3) *slash3 = '\0';
					int ok = 1;
					for (size_t i = 0; tmp[i]; i++)
						if (tmp[i] < '0' || tmp[i] > '9') { ok = 0; break; }
					/* tid space is <= MAX_THREADS (512); longer strings wrap in atoi. */
					if (strlen(tmp) > 4)
						ok = 0;
					if (!ok) { kfree(h); kfree(pp); kfree(f); return -1; }
					tid = atoi(tmp);
					if (!slash3) {
						h->kind = 17;
						h->pid = tid;
						f->type = FS_TYPE_DIR;
						f->size = 0;
					} else {
						const char *trest = tidp + (slash3 - tmp) + 1;
						if (strncmp(trest, "stat", 4) == 0 && trest[4] == '\0')
							h->file_id = 1;
						else if (strncmp(trest, "status", 6) == 0 && trest[6] == '\0')
							h->file_id = 2;
						else if (strncmp(trest, "statm", 5) == 0 && trest[5] == '\0')
							h->file_id = 3;
						else if (strncmp(trest, "cmdline", 7) == 0 && trest[7] == '\0')
							h->file_id = 0;
						else { kfree(h); kfree(pp); kfree(f); return -1; }
						h->kind = 3;
						h->pid = tid;
						h->is_task = 1;
						f->type = FS_TYPE_REG;
					}
				}
				if (h->kind == 3 && f->type == FS_TYPE_REG) {
					size_t cap = 4096;
					h->cache = (char *)kmalloc(cap);
					if (h->cache) {
						ssize_t full = 0;
						if (h->file_id == 0)
							full = procfs_show_cmdline(h->cache, cap, (void *)(uintptr_t)h->pid);
						else if (h->file_id == 1)
							full = procfs_show_stat(h->cache, cap, h);
						else if (h->file_id == 2)
							full = procfs_show_status(h->cache, cap, h);
						else if (h->file_id == 3)
							full = procfs_show_statm(h->cache, cap, (void *)(uintptr_t)h->pid);
						else if (h->file_id == 6)
							full = procfs_show_oom_score_adj(h->cache, cap, h->pid);
						if (full > 0) {
							f->size = (size_t)full;
							h->cache_len = f->size;
						} else {
							kfree(h->cache);
							h->cache = NULL;
						}
					}
				}
			} else if (strncmp(rest, "fd", 2) == 0 && (rest[2] == '\0' || rest[2] == '/')) {
				if (rest[2] == '\0') {
					h->kind = 5; h->pid = pid; f->type = FS_TYPE_DIR; f->size = 0;
					if (procfs_build_fd_dir(h) == 0)
						f->size = h->cache_len;
				} else {
					/* /proc/<pid>/fd/<n> */
					const char *rest2 = rest + 3; /* after 'fd/' */
					if (!rest2) { kfree(h); kfree(pp); kfree(f); return -1; }
					/* parse fd number */
					char tmp[16];
					size_t l = strlen(rest2);
					if (l == 0 || l >= sizeof(tmp)) { kfree(h); kfree(pp); kfree(f); return -1; }
					memcpy(tmp, rest2, l); tmp[l] = '\0';
					int ok = 1;
					for (size_t i = 0; i < l; i++) if (tmp[i] < '0' || tmp[i] > '9') { ok = 0; break; }
					/* fd table is 1024 entries; a longer string wraps in atoi. */
					if (ok && l > 4)
						ok = 0;
					if (!ok) { kfree(h); kfree(pp); kfree(f); return -1; }
					int fdnum = atoi(tmp);
					h->kind = 6; h->pid = pid; h->file_id = fdnum;
					/* represent as symlink */
					f->type = FS_TYPE_REG;
					/* compute symlink size below */
					size_t cap = 512;
					char *tmpbuf = (char*)kmalloc(cap);
					if (tmpbuf) {
						/* build link target */
						thread_t *t = procfs_thread_by_id(pid);
						struct fs_file *ff = procfs_fd_file(t, fdnum);
						if (ff) {
							const char *target = ff->path ? ff->path : "(anon)";
							size_t tlen = strlen(target);
							if (tlen >= cap) tlen = cap - 1;
							memcpy(tmpbuf, target, tlen);
							f->size = tlen;
						} else {
							const char *not = "(invalid)";
							size_t tlen = strlen(not);
							if (tlen >= cap) tlen = cap - 1;
							memcpy(tmpbuf, not, tlen);
							f->size = tlen;
						}
						kfree(tmpbuf);
					}
				}
			} else {
				/* other pid children: cmdline, stat, status, statm, mounts */
			if (strncmp(rest, "cmdline", 7) == 0 && rest[7] == '\0') {
					h->kind = 3; h->pid = pid; h->file_id = 0; f->type = FS_TYPE_REG;
				} else if (strncmp(rest, "stat", 4) == 0 && rest[4] == '\0') {
					h->kind = 3; h->pid = pid; h->file_id = 1; f->type = FS_TYPE_REG;
				} else if (strncmp(rest, "status", 6) == 0 && rest[6] == '\0') {
					h->kind = 3; h->pid = pid; h->file_id = 2; f->type = FS_TYPE_REG;
				} else if (strncmp(rest, "statm", 5) == 0 && rest[5] == '\0') {
					h->kind = 3; h->pid = pid; h->file_id = 3; f->type = FS_TYPE_REG;
				} else if (strcmp(rest, "maps") == 0) {
					if (procfs_self_maps(h, pid) != 0) {
						kfree(h->cache); kfree(h); kfree(pp); kfree(f);
						return -1;
					}
					h->kind = 3; h->pid = pid; h->file_id = 7;
					f->type = FS_TYPE_REG; f->size = h->cache_len;
					f->driver_private = h;
					*out_file = f;
					return 0;
				} else if (strncmp(rest, "environ", 7) == 0 && rest[7] == '\0') {
					h->kind = 3; h->pid = pid; h->file_id = 4; f->type = FS_TYPE_REG;
				} else if (strncmp(rest, "cgroup", 6) == 0 && rest[6] == '\0') {
					if (!procfs_thread_by_id(pid)) { kfree(h); kfree(pp); kfree(f); return -1; }
					h->kind = 3; h->pid = pid; h->file_id = 5; f->type = FS_TYPE_REG;
				} else if (strncmp(rest, "oom_score_adj", 13) == 0 && rest[13] == '\0') {
					if (!procfs_thread_by_id(pid)) { kfree(h); kfree(pp); kfree(f); return -1; }
					h->kind = 3; h->pid = pid; h->file_id = 6; f->type = FS_TYPE_REG;
				} else if (strncmp(rest, "mounts", 6) == 0 && rest[6] == '\0') {
					/* /proc/self/mounts == /proc/mounts (Linux) */
					h->kind = 7; h->file_id = 16; f->type = FS_TYPE_REG; f->size = 0;
					f->driver_private = h;
					procfs_fill_kind7_cache(h, f);
					*out_file = f;
					return 0;
				} else if (strncmp(rest, "exe", 3) == 0 && rest[3] == '\0') {
					/* readlink target of the running binary; systemd PID 1 needs it */
					h->kind = 18;
					h->pid = pid;
					h->file_id = 0;
					f->type = FS_TYPE_REG;
					f->size = procfs_link_target_len(h);
					/* This is a link, not kind-3 cmdline. Falling
					 * through replaces its size with cmdline length,
					 * truncating readlink's executable path. */
					f->driver_private = h;
					*out_file = f;
					return 0;
				} else if (strncmp(rest, "mountinfo", 9) == 0 && rest[9] == '\0') {
					/* /proc/self/mountinfo == /proc/mountinfo (lsblk needs it) */
					h->kind = 7; h->file_id = 19; f->type = FS_TYPE_REG; f->size = 0;
					f->driver_private = h;
					procfs_fill_kind7_cache(h, f);
					*out_file = f;
					return 0;
				} else {
					kfree(h); kfree(pp); kfree(f); return -1;
				}
				/* compute size */
				size_t cap = (h->file_id == 4) ? (16u * 1024u) : 4096u;
				h->cache = (char*)kmalloc(cap);
				if (h->cache) {
					ssize_t full = 0;
					if (h->file_id == 0) full = procfs_show_cmdline(h->cache, cap, (void*)(uintptr_t)h->pid);
					else if (h->file_id == 1) full = procfs_show_stat(h->cache, cap, h);
					else if (h->file_id == 2) full = procfs_show_status(h->cache, cap, h);
					else if (h->file_id == 3) full = procfs_show_statm(h->cache, cap, (void*)(uintptr_t)h->pid);
					else if (h->file_id == 4) full = procfs_show_environ(h->cache, cap, (void*)(uintptr_t)h->pid);
					else if (h->file_id == 5) full = procfs_show_cgroup(h->cache, cap, h->pid);
					if (full > 0) {
						f->size = (size_t)full;
						h->cache_len = f->size;
					} else {
						kfree(h->cache);
						h->cache = NULL;
					}
				}
			}
		}
    }

    /* Plain /proc files: snapshot once so multi-read/getdents offsets stay stable. */
    if (h->kind == 7)
        procfs_fill_kind7_cache(h, f);

    f->driver_private = h;
    *out_file = f;
    return 0;
}

static ssize_t procfs_read(struct fs_file *file, void *buf, size_t size, size_t offset) {
    if (!file || !file->driver_private || !buf) return -1;
    struct procfs_handle *h = (struct procfs_handle*)file->driver_private;
    if (!h) return -1;

    /* /proc root and /proc/<pid>/fd — snapshots built at open. */
    if (h->kind == 1 || h->kind == 5 || h->kind == 19) {
        if (h->kind == 5 && !h->cache) {
            unsigned long irqf;
            acquire_irqsave(&procfs_lock, &irqf);
            if (!h->cache)
                (void)procfs_build_fd_dir(h);
            release_irqrestore(&procfs_lock, irqf);
        }
        if (h->kind == 19 && !h->cache)
            (void)procfs_build_ns_dir(h);
        if (!h->cache)
            return 0;
        if ((size_t)offset >= h->cache_len)
            return 0;
        size_t to_copy = h->cache_len - (size_t)offset;
        if (to_copy > size)
            to_copy = size;
        memcpy(buf, h->cache + offset, to_copy);
        return (ssize_t)to_copy;
    }

    if (h->kind == 2) {
        /* /proc/<pid> directory entries */
		const char *names[] = { "task", "cmdline", "stat", "status", "statm", "environ", "mounts", "mountinfo", "exe", "cgroup", "oom_score_adj", "ns", "maps" };
		const uint8_t types[] = { EXT2_FT_DIR, EXT2_FT_REG_FILE, EXT2_FT_REG_FILE,
								   EXT2_FT_REG_FILE, EXT2_FT_REG_FILE, EXT2_FT_REG_FILE,
								   EXT2_FT_REG_FILE, EXT2_FT_REG_FILE, EXT2_FT_SYMLINK, EXT2_FT_REG_FILE,
								   EXT2_FT_REG_FILE, EXT2_FT_DIR, EXT2_FT_REG_FILE };
        size_t pos = 0;
        size_t written = 0;
        uint8_t *out = (uint8_t*)buf;
        /* if pid has fd dir, include 'fd' as directory entry first */
        thread_t *ttmp = procfs_thread_by_id(h->pid);
        int include_fd = (ttmp != NULL);
        int start_idx = 0;
        if (include_fd) {
            /* add fd entry before others */
            const char *fname = "fd";
            size_t namelen = strlen(fname);
            size_t rec_len = 8 + namelen;
            rec_len = (rec_len + 3) & ~3u;
            if (pos + rec_len <= offset) {
                pos += rec_len;
            } else {
                if (written < size) {
                    size_t entry_off = 0;
                    if ((size_t)offset > pos) entry_off = (size_t)offset - pos;
                    uint8_t tmpent[512];
                    if (rec_len <= sizeof(tmpent)) {
                        for (size_t zi = 0; zi < sizeof(tmpent); zi++) tmpent[zi] = 0;
                        struct ext2_dir_entry de;
                        de.inode = 2;
                        de.rec_len = (uint16_t)rec_len;
                        de.name_len = (uint8_t)namelen;
                        de.file_type = EXT2_FT_DIR;
                        memcpy(tmpent, &de, 8);
                        memcpy(tmpent + 8, fname, namelen);
                        size_t avail = size - written;
                        size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
                        if (tocopy > avail) tocopy = avail;
                        if (tocopy > 0) memcpy(out + written, tmpent + entry_off, tocopy);
                        written += tocopy;
                    }
                }
                pos += rec_len;
            }
        }
		for (size_t idx = 0; idx < sizeof(names) / sizeof(names[0]); idx++) {
            size_t namelen = strlen(names[idx]);
            size_t rec_len = 8 + namelen;
            rec_len = (rec_len + 3) & ~3u;
            if (pos + rec_len <= offset) { pos += rec_len; continue; }
            if (written >= size) break;
            size_t entry_off = 0;
            if ((size_t)offset > pos) entry_off = (size_t)offset - pos;
            uint8_t tmp[512];
            if (rec_len > sizeof(tmp)) { pos += rec_len; continue; }
            struct ext2_dir_entry de;
            de.inode = (uint32_t)(idx + 1);
            de.rec_len = (uint16_t)rec_len;
            de.name_len = (uint8_t)namelen;
            de.file_type = types[idx];
            memcpy(tmp, &de, 8);
            memcpy(tmp + 8, names[idx], namelen);
            size_t avail = size - written;
            size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
            if (tocopy > avail) tocopy = avail;
            if (tocopy > 0) memcpy(out + written, tmp + entry_off, tocopy);
            written += tocopy;
            pos += rec_len;
        }
        return (ssize_t)written;
    }

	/* /proc/sys directory listing */
	if (h->kind == 8) {
		const char *names_root[] = { "kernel", "fs" };
		const char *names_kernel[] = {
			"hostname", "domainname", "ostype", "osrelease", "version", "pid_max"
		};
		const char *names_random[] = { "boot_id" };
		const char *names_fs[] = { "file-max", "nr_open" };
		const char *const *names;
		int ncount;
		int is_file_dir;
		if (h->file_id == 1) {
			names = names_kernel;
			ncount = (int)(sizeof(names_kernel) / sizeof(names_kernel[0]));
			is_file_dir = 1;
		} else if (h->file_id == 3) {
			names = names_random;
			ncount = (int)(sizeof(names_random) / sizeof(names_random[0]));
			is_file_dir = 1;
		} else if (h->file_id == 2) {
			names = names_fs;
			ncount = (int)(sizeof(names_fs) / sizeof(names_fs[0]));
			is_file_dir = 1;
		} else {
			names = names_root;
			ncount = (int)(sizeof(names_root) / sizeof(names_root[0]));
			is_file_dir = 0;
		}
		size_t pos = 0;
		size_t written = 0;
		uint8_t *out = (uint8_t*)buf;
		for (int idx = 0; idx < ncount; idx++) {
			size_t namelen = strlen(names[idx]);
			size_t rec_len = 8 + namelen;
			rec_len = (rec_len + 3) & ~3u;
			if (pos + rec_len <= offset) { pos += rec_len; continue; }
			if (written >= size) break;
			size_t entry_off = 0;
			if ((size_t)offset > pos) entry_off = (size_t)offset - pos;
			uint8_t tmp[256];
			struct ext2_dir_entry de;
			de.inode = (uint32_t)(2000 + idx);
			de.rec_len = (uint16_t)rec_len;
			de.name_len = (uint8_t)namelen;
			de.file_type = is_file_dir ? EXT2_FT_REG_FILE : EXT2_FT_DIR;
			for (size_t zi = 0; zi < sizeof(tmp); zi++) tmp[zi] = 0;
			memcpy(tmp, &de, 8);
			memcpy(tmp + 8, names[idx], namelen);
			size_t avail = size - written;
			size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
			if (tocopy > avail) tocopy = avail;
			if (tocopy > 0) memcpy(out + written, tmp + entry_off, tocopy);
			written += tocopy;
			pos += rec_len;
		}
		return (ssize_t)written;
	}

    /* /proc/tty directory listing */
    if (h->kind == 12) {
        const char *names[] = { "drivers" };
        size_t pos = 0;
        size_t written = 0;
        uint8_t *out = (uint8_t*)buf;
        for (int idx = 0; idx < 1; idx++) {
            size_t namelen = strlen(names[idx]);
            size_t rec_len = 8 + namelen;
            rec_len = (rec_len + 3) & ~3u;
            if (pos + rec_len <= offset) { pos += rec_len; continue; }
            if (written >= size) break;
            size_t entry_off = ((size_t)offset > pos) ? ((size_t)offset - pos) : 0;
            uint8_t tmp[128];
            memset(tmp, 0, sizeof(tmp));
            struct ext2_dir_entry de;
            de.inode = (uint32_t)(3100 + idx);
            de.rec_len = (uint16_t)rec_len;
            de.name_len = (uint8_t)namelen;
            de.file_type = EXT2_FT_REG_FILE;
            memcpy(tmp, &de, 8);
            memcpy(tmp + 8, names[idx], namelen);
            size_t avail = size - written;
            size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
            if (tocopy > avail) tocopy = avail;
            if (tocopy > 0) memcpy(out + written, tmp + entry_off, tocopy);
            written += tocopy;
            pos += rec_len;
        }
        return (ssize_t)written;
    }

    /* /proc/net directory listing */
    if (h->kind == 14) {
        static const char *names[] = { "tcp", "tcp6", "udp", "udp6", "raw", "raw6", "unix", "arp", "dev", "route", "dhcp" };
        size_t pos = 0;
        size_t written = 0;
        uint8_t *out = (uint8_t *)buf;
        for (size_t idx = 0; idx < sizeof(names) / sizeof(names[0]); idx++) {
            size_t namelen = strlen(names[idx]);
            size_t rec_len = 8 + namelen;
            rec_len = (rec_len + 3) & ~3u;
            if (pos + rec_len <= offset) {
                pos += rec_len;
                continue;
            }
            if (written >= size) break;
            size_t entry_off = ((size_t)offset > pos) ? ((size_t)offset - pos) : 0;
            uint8_t tmp[128];
            memset(tmp, 0, sizeof(tmp));
            struct ext2_dir_entry de;
            de.inode = (uint32_t)(4000u + (uint32_t)idx);
            de.rec_len = (uint16_t)rec_len;
            de.name_len = (uint8_t)namelen;
            de.file_type = EXT2_FT_REG_FILE;
            memcpy(tmp, &de, 8);
            memcpy(tmp + 8, names[idx], namelen);
            size_t avail = size - written;
            size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
            if (tocopy > avail) tocopy = avail;
            if (tocopy > 0) memcpy(out + written, tmp + entry_off, tocopy);
            written += tocopy;
            pos += rec_len;
        }
        return (ssize_t)written;
    }

    /* /proc/bus directory listing */
    if (h->kind == 10) {
        const char *names[] = { "usb", "pci" };
        size_t pos = 0;
        size_t written = 0;
        uint8_t *out = (uint8_t*)buf;
        for (int idx = 0; idx < 2; idx++) {
            size_t namelen = strlen(names[idx]);
            size_t rec_len = 8 + namelen;
            rec_len = (rec_len + 3) & ~3u;
            if (pos + rec_len <= offset) { pos += rec_len; continue; }
            if (written >= size) break;
            size_t entry_off = ((size_t)offset > pos) ? ((size_t)offset - pos) : 0;
            uint8_t tmp[128];
            memset(tmp, 0, sizeof(tmp));
            struct ext2_dir_entry de;
            de.inode = (uint32_t)(3000 + idx);
            de.rec_len = (uint16_t)rec_len;
            de.name_len = (uint8_t)namelen;
            de.file_type = EXT2_FT_DIR;
            memcpy(tmp, &de, 8);
            memcpy(tmp + 8, names[idx], namelen);
            size_t avail = size - written;
            size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
            if (tocopy > avail) tocopy = avail;
            if (tocopy > 0) memcpy(out + written, tmp + entry_off, tocopy);
            written += tocopy;
            pos += rec_len;
        }
        return (ssize_t)written;
    }

    /* /proc/bus/pci directory listing */
    if (h->kind == 16) {
        const char *names[] = { "devices" };
        size_t pos = 0;
        size_t written = 0;
        uint8_t *out = (uint8_t*)buf;
        for (int idx = 0; idx < 1; idx++) {
            size_t namelen = strlen(names[idx]);
            size_t rec_len = 8 + namelen;
            rec_len = (rec_len + 3) & ~3u;
            if (pos + rec_len <= offset) { pos += rec_len; continue; }
            if (written >= size) break;
            size_t entry_off = ((size_t)offset > pos) ? ((size_t)offset - pos) : 0;
            uint8_t tmp[128];
            memset(tmp, 0, sizeof(tmp));
            struct ext2_dir_entry de;
            de.inode = (uint32_t)(3100 + idx);
            de.rec_len = (uint16_t)rec_len;
            de.name_len = (uint8_t)namelen;
            de.file_type = EXT2_FT_REG_FILE;
            memcpy(tmp, &de, 8);
            memcpy(tmp + 8, names[idx], namelen);
            size_t avail = size - written;
            size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
            if (tocopy > avail) tocopy = avail;
            if (tocopy > 0) memcpy(out + written, tmp + entry_off, tocopy);
            written += tocopy;
            pos += rec_len;
        }
        return (ssize_t)written;
    }

    /* /proc/scsi directory listing */
    if (h->kind == 13) {
        /* /proc/scsi: list file "scsi" */
        const char *names[] = { "scsi" };
        size_t pos = 0;
        size_t written = 0;
        uint8_t *out = (uint8_t*)buf;
        for (int idx = 0; idx < 1; idx++) {
            size_t namelen = strlen(names[idx]);
            size_t rec_len = 8 + namelen;
            rec_len = (rec_len + 3) & ~3u;
            if (pos + rec_len <= offset) { pos += rec_len; continue; }
            if (written >= size) break;
            size_t entry_off = ((size_t)offset > pos) ? ((size_t)offset - pos) : 0;
            uint8_t tmp[128];
            memset(tmp, 0, sizeof(tmp));
            struct ext2_dir_entry de;
            de.inode = (uint32_t)(3200 + idx);
            de.rec_len = (uint16_t)rec_len;
            de.name_len = (uint8_t)namelen;
            de.file_type = EXT2_FT_REG_FILE;
            memcpy(tmp, &de, 8);
            memcpy(tmp + 8, names[idx], namelen);
            size_t avail = size - written;
            size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
            if (tocopy > avail) tocopy = avail;
            if (tocopy > 0) memcpy(out + written, tmp + entry_off, tocopy);
            written += tocopy;
        }
        return (ssize_t)written;
    }
    if (h->kind == 11) {
        const char *names[] = { "devices" };
        size_t pos = 0;
        size_t written = 0;
        uint8_t *out = (uint8_t*)buf;
        for (int idx = 0; idx < 1; idx++) {
            size_t namelen = strlen(names[idx]);
            size_t rec_len = 8 + namelen;
            rec_len = (rec_len + 3) & ~3u;
            if (pos + rec_len <= offset) { pos += rec_len; continue; }
            if (written >= size) break;
            size_t entry_off = ((size_t)offset > pos) ? ((size_t)offset - pos) : 0;
            uint8_t tmp[128];
            memset(tmp, 0, sizeof(tmp));
            struct ext2_dir_entry de;
            de.inode = (uint32_t)(3010 + idx);
            de.rec_len = (uint16_t)rec_len;
            de.name_len = (uint8_t)namelen;
            de.file_type = EXT2_FT_REG_FILE;
            memcpy(tmp, &de, 8);
            memcpy(tmp + 8, names[idx], namelen);
            size_t avail = size - written;
            size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
            if (tocopy > avail) tocopy = avail;
            if (tocopy > 0) memcpy(out + written, tmp + entry_off, tocopy);
            written += tocopy;
            pos += rec_len;
        }
        return (ssize_t)written;
    }

    /* regular file */
    if (h->kind == 3) {
        if (!h->cache) return 0;
        if ((size_t)offset >= h->cache_len) return 0;
        size_t to_copy = h->cache_len - (size_t)offset;
        if (to_copy > size) to_copy = size;
        memcpy(buf, h->cache + offset, to_copy);
        return (ssize_t)to_copy;
    }

	/* /proc/<pid>/task — list thread ids */
	if (h->kind == 15) {
        if (offset == 0) h->file_id = 0;
        size_t written = 0;
        uint8_t *out = (uint8_t*)buf;
        
        int cnt = thread_get_count();
        for (int i = h->file_id; i < cnt; i++) {
            thread_t *t = thread_get_by_index(i);
            if (!t || t->process == NULL || t->process->pid != (uint64_t)(unsigned)h->pid) {
                h->file_id = i + 1;
                continue;
            }
            char namebuf[32];
            int nlen = snprintf(namebuf, sizeof(namebuf), "%d", (int)t->tid);
            if (nlen <= 0) {
                h->file_id = i + 1;
                continue;
            }
            size_t namelen = (size_t)nlen;
            size_t rec_len = 8 + namelen;
            rec_len = (rec_len + 3) & ~3u;
            if (written + rec_len > size) break;
            
            struct ext2_dir_entry de;
            de.inode = (uint32_t)t->tid;
            de.rec_len = (uint16_t)rec_len;
            de.name_len = (uint8_t)namelen;
            de.file_type = EXT2_FT_DIR;
            memcpy(out + written, &de, 8);
            memcpy(out + written + 8, namebuf, namelen);
            for (size_t z = 8 + namelen; z < rec_len; z++) out[written + z] = 0;
            
            written += rec_len;
            h->file_id = i + 1;
        }
        return (ssize_t)written;
	}
	/* /proc/<pid>/task/<tid> — same files as pid dir */
	if (h->kind == 17) {
		const char *tnames[4] = { "cmdline", "stat", "status", "statm" };
		size_t pos = 0;
		size_t written = 0;
		uint8_t *out = (uint8_t*)buf;
		for (int idx = 0; idx < 4; idx++) {
			size_t namelen = strlen(tnames[idx]);
			size_t rec_len = 8 + namelen;
			rec_len = (rec_len + 3) & ~3u;
			if (pos + rec_len <= offset) { pos += rec_len; continue; }
			if (written >= size) break;
			size_t entry_off = (offset > pos) ? (size_t)(offset - pos) : 0;
			uint8_t tmp[256];
			struct ext2_dir_entry de;
			de.inode = (uint32_t)(idx + 1);
			de.rec_len = (uint16_t)rec_len;
			de.name_len = (uint8_t)namelen;
			de.file_type = EXT2_FT_REG_FILE;
			memset(tmp, 0, sizeof(tmp));
			memcpy(tmp, &de, 8);
			memcpy(tmp + 8, tnames[idx], namelen);
			size_t tocopy = rec_len - entry_off;
			if (tocopy > size - written) tocopy = size - written;
			if (tocopy > 0) memcpy(out + written, tmp + entry_off, tocopy);
			written += tocopy;
			pos += rec_len;
		}
		return (ssize_t)written;
	}

	/* pid fd directory listing is served from the open-time snapshot (kind 1 path). */
	/* /proc/<pid>/exe, /proc/self, /proc/thread-self link bodies */
	if (h->kind == 18) {
		char *target = procfs_pid_link_target(h);
		if (!target) return -1;
		size_t tlen = strlen(target);
		ssize_t ret = 0;
		if ((size_t)offset < tlen) {
			size_t tocopy = tlen - (size_t)offset;
			if (tocopy > size) tocopy = size;
			memcpy(buf, target + offset, tocopy);
			ret = (ssize_t)tocopy;
		}
		kfree(target);
		return ret;
	}

	/* pid fd symlink target */
	if (h->kind == 6) {
		thread_t *t = procfs_thread_by_id(h->pid);
		if (!t) return 0;
		int fdnum = h->file_id;
		const char *target = "(invalid)";
		struct fs_file *ff = procfs_fd_file(t, fdnum);
		if (ff)
			target = ff->path ? ff->path : "(anon)";
		size_t tlen = strlen(target);
		if ((size_t)offset >= tlen) return 0;
		size_t tocopy = tlen - (size_t)offset;
		if (tocopy > size) tocopy = size;
		memcpy(buf, target + offset, tocopy);
		return (ssize_t)tocopy;
	}

	/* top-level files like meminfo/uptime/stat/mounts */
	if (h->kind == 7) {
        /* Open has many early-return paths that skip cache fill — generate now. */
        if (!h->cache)
            procfs_fill_kind7_cache(h, file);
        if (!h->cache) return 0;
        if ((size_t)offset >= h->cache_len) return 0;
        size_t to_copy = h->cache_len - (size_t)offset;
        if (to_copy > size) to_copy = size;
        memcpy(buf, h->cache + offset, to_copy);
        return (ssize_t)to_copy;
	}

	/* /proc/sys/* files */
	if (h->kind == 9) {
		char tmpbuf[256];
		ssize_t full = procfs_sysctl_show(h->file_id, tmpbuf, sizeof(tmpbuf));
		if (full < 0) return -1;
		size_t len = (size_t)full;
		if ((size_t)offset >= len) return 0;
		size_t tocopy = len - (size_t)offset;
		if (tocopy > size) tocopy = size;
		memcpy(buf, tmpbuf + offset, tocopy);
		return (ssize_t)tocopy;
	}

    return -1;
}

static void procfs_release(struct fs_file *file) {
    if (!file) return;
    if (file->driver_private) {
        struct procfs_handle *h = (struct procfs_handle*)file->driver_private;
        if (h->cache) kfree(h->cache);
        kfree(h);
    }
    if (file->path) kfree((void*)file->path);
    kfree(file);
}

int procfs_fill_stat(struct fs_file *file, struct stat *st) {
    if (!file || !st || !file->driver_private) return -1;
    struct procfs_handle *h = (struct procfs_handle*)file->driver_private;
    if (!h) return -1;
    if (h->kind == 1 || h->kind == 2 || h->kind == 5 || h->kind == 8 || h->kind == 10 ||
        h->kind == 11 || h->kind == 12 || h->kind == 13 || h->kind == 14 || h->kind == 15 ||
        h->kind == 16 || h->kind == 17 || h->kind == 19) {
        st->st_ino = (h->kind == 2 && h->pid > 0) ? (ino_t)((unsigned)h->pid + 100u)
                   : (h->kind == 5 && h->pid > 0) ? (ino_t)((unsigned)h->pid + 200u)
                   : 1;
        st->st_mode = S_IFDIR | 0555;
        st->st_nlink = 2;
        if (h->kind == 2) {
            thread_t *pt = procfs_thread_by_id(h->pid);
            if (pt) {
                st->st_uid = (uid_t)pt->euid;
                st->st_gid = (gid_t)pt->egid;
            }
        }
    } else if (h->kind == 6) {
        /* fd links are symlinks */
        st->st_ino = 0;
        st->st_mode = S_IFLNK | 0777;
        st->st_nlink = 1;
        st->st_size = (off_t)file->size;
    } else if (h->kind == 18) {
        /* exe/self links: S_IFLNK so readlink(2) accepts them */
        st->st_ino = 0;
        st->st_mode = S_IFLNK | 0777;
        st->st_nlink = 1;
        st->st_size = (off_t)file->size;
    } else if (h->kind == 9) {
        int rw = (h->file_id == SYSCTL_HOSTNAME || h->file_id == SYSCTL_DOMAINNAME ||
                  h->file_id == SYSCTL_FILE_MAX || h->file_id == SYSCTL_NR_OPEN);
        st->st_ino = 0;
        st->st_mode = S_IFREG | (rw ? 0644 : 0444);
        st->st_nlink = 1;
        st->st_size = (off_t)file->size;
    } else if (h->kind == 7 && h->file_id == 60) {
        /* /proc/net/dhcp is a control file: root may open it for writing so
         * "echo 1 > /proc/net/dhcp" reaches procfs_write(); store rechecks
         * CAP_NET_ADMIN. Linux exposes similar proc controls as 0644. */
        st->st_ino = 0;
        st->st_mode = S_IFREG | 0644;
        st->st_nlink = 1;
        st->st_size = (off_t)file->size;
    } else {
        st->st_ino = 0;
        st->st_mode = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_size = (off_t)file->size;
    }
    if (h->kind != 2) {
        st->st_uid = 0;
        st->st_gid = 0;
    }
    st->st_atime = st->st_mtime = st->st_ctime = (time_t)rtc_ticks;
    return 0;
}

int procfs_register(void) {
    procfs_ops.name = "procfs";
    procfs_ops.create = procfs_create;
    procfs_ops.open = procfs_open;
    procfs_ops.read = procfs_read;
    procfs_ops.write = procfs_write;
    procfs_ops.release = procfs_release;
    procfs_ops.chmod = NULL;
    procfs_driver.ops = &procfs_ops;
    procfs_driver.driver_data = NULL;
    procfs_lock.lock = 0;
    return fs_register_driver(&procfs_driver);
}

int procfs_unregister(void) {
    return fs_unregister_driver(&procfs_driver);
}

int procfs_mount(const char *path) {
    if (!path) return -1;
    return fs_mount(path, &procfs_driver);
}
