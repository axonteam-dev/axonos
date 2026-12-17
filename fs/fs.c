#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <fs.h>
#include <stat.h>
#include <heap.h>
#include <vga.h>
#include <ext2.h>
/* driver-specific stat helpers */
#include <sysfs.h>
#include <ramfs.h>
#include <procfs.h>
#include <devfs.h>
#include <fat32.h>
#include <minix.h>
#include <isofs.h>
#include <squashfs.h>
#include <overlayfs.h>
#include <klog.h>
#include <spinlock.h>
#include <process.h>
#include <thread.h>
#include <ns.h>

#ifndef EIO
#define EIO 5
#endif

#define MAX_FS_DRIVERS 16
#define MAX_FS_MOUNTS NS_MNT_MAX

/* Mount topology belongs to the caller's mount namespace. Namespace clones
 * copy this table; subsequent mount/unmount operations update only that copy. */
#define mount_entry ns_mount
static struct mount_entry *fs_current_mounts(void)
{
	return ns_mnt_vec(NULL);
}

int fs_path_is_private_mount_backing(const char *path)
{
        static const char prefix[] = "/run/.axon-private-tmpfs-";
        return path && strncmp(path, prefix, sizeof(prefix) - 1) == 0;
}

static int *fs_current_mount_count(void)
{
	int *count = NULL;
	(void)ns_mnt_vec(&count);
	return count;
}
#define g_mounts (fs_current_mounts())
#define g_mount_count (*fs_current_mount_count())
#define FS_MOUNT_RDONLY 1ULL

static struct fs_driver *g_drivers[MAX_FS_DRIVERS];
static int g_drivers_count = 0;
static spinlock_t file_limit_lock;
/* 0 is reserved for an unset handle. Linux new_encode_dev(0, minor). */
static uint32_t next_mount_minor = 2;

static uint64_t fs_new_mount_device(void) {
        uint32_t minor = __atomic_load_n(&next_mount_minor, __ATOMIC_RELAXED);
        do {
                if (minor >= (1u << 20)) return 0;
        } while (!__atomic_compare_exchange_n(&next_mount_minor, &minor, minor + 1,
                                               1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
        return (uint64_t)((minor & 0xffu) | ((minor & ~0xffu) << 12));
}
static uint64_t file_limit_max = 65536;
static uint64_t file_limit_count;
static uint32_t nr_open_limit = PROCESS_MAX_FD;

/* OFD locks belong to an open file description, not a PID. They protect
 * sysusers' /etc/.pwd.lock against concurrent writers, including when one fd
 * is dup'd/forked. Support the whole-file locks it uses (start=0,len=0). */
#define OFD_LOCK_MAX 128
struct ofd_lock_entry {
        struct fs_file *owner;
        dev_t dev;
        ino_t ino;
        short type; /* Linux F_RDLCK=0, F_WRLCK=1 */
};
static struct ofd_lock_entry ofd_locks[OFD_LOCK_MAX];
static spinlock_t ofd_lock_guard;

int fs_ofd_lock_try(struct fs_file *file, short type, short *conflict, int query) {
        if (!file || (type != 0 && type != 1 && type != 2)) return -22;
        struct stat st;
        if (vfs_fstat(file, &st) != 0 || !st.st_ino ||
            (st.st_mode & 0170000u) != S_IFREG) return -22;

        unsigned long flags;
        acquire_irqsave(&ofd_lock_guard, &flags);
        int owned = -1, free_slot = -1;
        short blocked = 2; /* F_UNLCK */
        for (int i = 0; i < OFD_LOCK_MAX; ++i) {
                struct ofd_lock_entry *e = &ofd_locks[i];
                if (!e->owner) {
                        if (free_slot < 0) free_slot = i;
                        continue;
                }
                if (e->owner == file) {
                        owned = i;
                        continue;
                }
                if (e->dev == st.st_dev && e->ino == st.st_ino &&
                    type != 2 && (type == 1 || e->type == 1))
                        blocked = e->type;
        }
        if (conflict) *conflict = blocked;
        int result = 0;
        if (query)
                result = 0;
        else if (type != 2 && blocked != 2)
                result = -11; /* EAGAIN: wait outside spinlock */
        else if (type == 2 && owned >= 0)
                ofd_locks[owned].owner = NULL;
        else if (type != 2 && owned >= 0)
                ofd_locks[owned].type = type;
        else if (type != 2 && free_slot >= 0)
                ofd_locks[free_slot] = (struct ofd_lock_entry) {
                        .owner = file, .dev = st.st_dev, .ino = st.st_ino, .type = type,
                };
        else if (type != 2)
                result = -37; /* ENOLCK */
        release_irqrestore(&ofd_lock_guard, flags);
        return result;
}

static void fs_ofd_lock_release(struct fs_file *file) {
        unsigned long flags;
        acquire_irqsave(&ofd_lock_guard, &flags);
        for (int i = 0; i < OFD_LOCK_MAX; ++i)
                if (ofd_locks[i].owner == file)
                        ofd_locks[i].owner = NULL;
        release_irqrestore(&ofd_lock_guard, flags);
}

uint64_t fs_file_max_get(void) { return __atomic_load_n(&file_limit_max, __ATOMIC_ACQUIRE); }
uint32_t fs_nr_open_get(void) { return __atomic_load_n(&nr_open_limit, __ATOMIC_ACQUIRE); }
int fs_file_open_error_get(void) {
        thread_t *t = thread_current();
        return t ? t->fs_open_error : 0;
}

int fs_file_max_set(uint64_t value) {
        if (!value || value > 0x7fffffffffffffffULL) return -22;
        unsigned long flags;
        acquire_irqsave(&file_limit_lock, &flags);
        file_limit_max = value;
        release_irqrestore(&file_limit_lock, flags);
        return 0;
}

int fs_nr_open_set(uint64_t value) {
        /* The present fd table is fixed-size, not a sparse billion-entry array.
         * Reject unsupported sizes instead of advertising nonexistent capacity. */
        if (value < 64 || value > PROCESS_MAX_FD) return -22;
        __atomic_store_n(&nr_open_limit, (uint32_t)value, __ATOMIC_RELEASE);
        return 0;
}

int fs_file_account(struct fs_file *file) {
        if (!file) return -9;
        unsigned long flags;
        acquire_irqsave(&file_limit_lock, &flags);
        if (!file->limit_accounted) {
                thread_t *caller = thread_current();
                if (file_limit_count >= file_limit_max && caller &&
                    caller->ring == 3 && caller->euid != 0) {
                        release_irqrestore(&file_limit_lock, flags);
                        return -23; /* ENFILE */
                }
                file_limit_count++;
                __atomic_store_n(&file->fd_refcount, 0, __ATOMIC_RELEASE);
                file->limit_accounted = 1;
        }
        release_irqrestore(&file_limit_lock, flags);
        return 0;
}

static void fs_file_unaccount(struct fs_file *file) {
        unsigned long flags;
        acquire_irqsave(&file_limit_lock, &flags);
        if (file->limit_accounted) {
                file->limit_accounted = 0;
                if (file_limit_count) file_limit_count--;
        }
        release_irqrestore(&file_limit_lock, flags);
}
int fs_mount_count(void) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int count = g_mount_count;
        ns_mount_table_unlock(flags);
        return count;
}

static int fs_mount_get_locked(int index, char *out_path, size_t out_path_len, char *out_fs_name, size_t out_fs_name_len) {
        if (index < 0 || index >= g_mount_count) return -1;
        if (!out_path || out_path_len == 0 || !out_fs_name || out_fs_name_len == 0) return -1;

        struct mount_entry *m = &g_mounts[index];
        if (!m->driver || !m->driver->ops || !m->driver->ops->name) return -1;

        size_t plen = strlen(m->path);
        if (plen >= out_path_len) plen = out_path_len - 1;
        memcpy(out_path, m->path, plen);
        out_path[plen] = '\0';

        const char *fsn = m->driver->ops->name;
        size_t flen = strlen(fsn);
        if (flen >= out_fs_name_len) flen = out_fs_name_len - 1;
        memcpy(out_fs_name, fsn, flen);
        out_fs_name[flen] = '\0';
        return 0;
}

int fs_mount_get(int index, char *out_path, size_t out_path_len, char *out_fs_name, size_t out_fs_name_len) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int result = fs_mount_get_locked(index, out_path, out_path_len, out_fs_name, out_fs_name_len);
        ns_mount_table_unlock(flags);
        return result;
}

static int fs_mount_get_source_locked(int index, char *out_source, size_t out_source_len) {
        if (index < 0 || index >= g_mount_count || !out_source || out_source_len == 0)
                return -1;
        struct mount_entry *m = &g_mounts[index];
        if (!m->driver)
                return -1;
        const char *source = m->source;
        size_t len = strlen(source);
        if (len >= out_source_len)
                len = out_source_len - 1;
        memcpy(out_source, source, len);
        out_source[len] = '\0';
        return 0;
}

int fs_mount_get_source(int index, char *out_source, size_t out_source_len) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int result = fs_mount_get_source_locked(index, out_source, out_source_len);
        ns_mount_table_unlock(flags);
        return result;
}

static int fs_mount_set_source_locked(const char *path, const char *source) {
        if (!path || !source || !source[0] ||
            strlen(source) >= sizeof(g_mounts[0].source))
                return -1;
        for (int i = g_mount_count - 1; i >= 0; i--) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver || strcmp(m->path, path) != 0)
                        continue;
                strncpy(m->source, source, sizeof(m->source) - 1);
                m->source[sizeof(m->source) - 1] = '\0';
                return 0;
        }
        return -1;
}

int fs_mount_set_source(const char *path, const char *source) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int result = fs_mount_set_source_locked(path, source);
        ns_mount_table_unlock(flags);
        return result;
}

static uint64_t fs_mount_flags_locked(const char *path) {
        if (!path || path[0] != '/') return 0;
        size_t path_len = strlen(path);
        int best = -1;
        size_t best_len = 0;
        for (int i = 0; i < g_mount_count; i++) {
                const struct mount_entry *m = &g_mounts[i];
                size_t len = m->path_len;
                if (!m->driver || len == 0 || len > path_len ||
                    strncmp(path, m->path, len) != 0)
                        continue;
                if (len > 1 && path[len] != '\0' && path[len] != '/')
                        continue;
                if (best < 0 || len >= best_len) {
                        best = i;
                        best_len = len;
                }
        }
        return best < 0 ? 0 : g_mounts[best].flags;
}

uint64_t fs_mount_flags(const char *path) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        uint64_t result = fs_mount_flags_locked(path);
        ns_mount_table_unlock(flags);
        return result;
}

static int fs_mount_set_flags_locked(const char *path, uint64_t flags) {
        if (!path || path[0] != '/') return -1;
        size_t len = strlen(path);
        while (len > 1 && path[len - 1] == '/') len--;
        for (int i = g_mount_count - 1; i >= 0; i--) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver || m->path_len != len || memcmp(path, m->path, len) != 0)
                        continue;
                const uint64_t attr_mask = 1u /* MS_RDONLY */ | 2u /* MS_NOSUID */ |
                                           4u /* MS_NODEV */ | 8u /* MS_NOEXEC */;
                if (flags & 32u /* MS_REMOUNT */) {
                        m->flags |= flags & attr_mask;
                        if (!(flags & 1u /* MS_RDONLY */))
                                m->flags &= ~1ULL; /* remount,rw */
                        return 0;
                }
                if (flags & 4096u /* MS_BIND */) {
                        /* A bind mount inherits source mount attributes. The
                         * operation bits MS_BIND/MS_REC are not attributes. */
                        m->flags |= flags & attr_mask;
                        return 0;
                }
                m->flags = flags;
                return 0;
        }
        return -1;
}

int fs_mount_set_flags(const char *path, uint64_t flags) {
        unsigned long irqflags;
        ns_mount_table_lock(&irqflags);
        int result = fs_mount_set_flags_locked(path, flags);
        ns_mount_table_unlock(irqflags);
        return result;
}

static int fs_mount_update_flags_locked(const char *path, uint64_t set, uint64_t clear,
                           int recursive) {
        if (!path || path[0] != '/' || (set & clear)) return -1;
        size_t len = strlen(path);
        while (len > 1 && path[len - 1] == '/') len--;
        int changed = 0;
        int exact = 0;
        for (int i = 0; i < g_mount_count; i++) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver) continue;
                /* Covered layers at the same mountpoint are not affected. */
                int covered = 0;
                for (int j = i + 1; j < g_mount_count; j++)
                        if (g_mounts[j].driver && g_mounts[j].path_len == m->path_len &&
                            memcmp(g_mounts[j].path, m->path, m->path_len) == 0) {
                                covered = 1;
                                break;
                        }
                if (covered) continue;
                int match = m->path_len == len && memcmp(path, m->path, len) == 0;
                if (match) exact = 1;
                if (!match && recursive && len > 0 &&
                    (len == 1 || (m->path_len > len &&
                     memcmp(path, m->path, len) == 0 && m->path[len] == '/')))
                        match = 1;
                if (!match) continue;
                m->flags = (m->flags | set) & ~clear;
                changed++;
        }
        /* mount_setattr operates on the mount containing pathname even when
         * pathname itself is not a mountpoint. Apply the local attributes to
         * the deepest mounted ancestor; recursive callers also updated child
         * mounts above. */
        if (!exact) {
                int best = -1;
                size_t best_len = 0;
                for (int i = 0; i < g_mount_count; i++) {
                        struct mount_entry *m = &g_mounts[i];
                        size_t ml = m->path_len;
                        if (!m->driver || ml > len ||
                            strncmp(path, m->path, ml) != 0 ||
                            (ml > 1 && len > ml && path[ml] != '/'))
                                continue;
                        if (best < 0 || ml >= best_len) {
                                best = i;
                                best_len = ml;
                        }
                }
                if (best >= 0) {
                        g_mounts[best].flags = (g_mounts[best].flags | set) & ~clear;
                        changed++;
                }
        }
        return changed ? 0 : -1;
}

int fs_mount_update_flags(const char *path, uint64_t set, uint64_t clear,
                          int recursive) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int result = fs_mount_update_flags_locked(path, set, clear, recursive);
        ns_mount_table_unlock(flags);
        return result;
}

int fs_mount_is_readonly(const char *path)
{
        return !!(fs_mount_flags(path) & FS_MOUNT_RDONLY);
}

/* Translate a directory/file bind mount to its source path. Keep the logical
 * target separately in fs_file->path so /proc and unmount semantics stay
 * namespace-local. */
static int fs_translate_mount_path_locked(const char *path, char *out, size_t out_cap)
{
        if (!path || !out || out_cap == 0)
                return -1;
        size_t len = strlen(path);
        if (len >= out_cap)
                return -1;
        int best = -1;
        size_t best_len = 0;
        for (int i = 0; i < g_mount_count; i++) {
                struct mount_entry *m = &g_mounts[i];
                size_t ml = m->path_len;
                if (!m->driver || ml > len ||
                    strncmp(path, m->path, ml) != 0)
                        continue;
                if (m->bind_source[0] && !m->bind_directory && len != ml)
                        continue;
                if (ml > 1 && path[ml] != '\0' && path[ml] != '/')
                        continue;
                if (best < 0 || ml >= best_len) {
                        best = i;
                        best_len = ml;
                }
        }
        if (best < 0 || !g_mounts[best].bind_source[0]) {
                memcpy(out, path, len + 1);
                return 0;
        }
        struct mount_entry *m = &g_mounts[best];
        size_t src_len = strlen(m->bind_source);
        const char *suffix = path + best_len;
        const char *separator = (*suffix && src_len > 0 &&
            m->bind_source[src_len - 1] != '/' && *suffix != '/') ? "/" : "";
        int n = snprintf(out, out_cap, "%.*s%s%s", (int)src_len,
                         m->bind_source, separator, suffix);
        if (n < 0 || (size_t)n >= out_cap)
                return -1;
        return 0;
}

static int fs_translate_mount_path(const char *path, char *out, size_t out_cap)
{
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int result = fs_translate_mount_path_locked(path, out, out_cap);
        ns_mount_table_unlock(flags);
        return result;
}

static int fs_private_source_denied(const char *path)
{
        /* Service tempfs backing paths are never an ABI. The mount translator
         * reaches them internally only after this check on the visible path. */
        return fs_path_is_private_mount_backing(path);
}

static int fs_get_mount_children_locked(const char *dir_path, char names[][64], int max_count) {
        if (!dir_path || !names || max_count <= 0) return 0;

        /* normalize dir_path into a small fixed buffer */
        char dir[256];
        size_t dlen = strlen(dir_path);
        if (dlen == 0) return 0;
        if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1;
        memcpy(dir, dir_path, dlen);
        dir[dlen] = '\0';
        /* strip trailing slashes (except root) */
        while (dlen > 1 && dir[dlen - 1] == '/') {
                dir[dlen - 1] = '\0';
                dlen--;
        }
        if (dlen == 0) { dir[0] = '/'; dir[1] = '\0'; dlen = 1; }

        int out = 0;
        for (int i = 0; i < g_mount_count && out < max_count; i++) {
                if (!g_mounts[i].driver) continue;
                if (g_mounts[i].path[0] != '/') continue;

                /* normalize mount path (strip trailing slashes) */
                char mp[256];
                size_t mlen = g_mounts[i].path_len;
                if (mlen == 0) continue;
                if (mlen >= sizeof(mp)) mlen = sizeof(mp) - 1;
                memcpy(mp, g_mounts[i].path, mlen);
                mp[mlen] = '\0';
                while (mlen > 1 && mp[mlen - 1] == '/') {
                        mp[mlen - 1] = '\0';
                        mlen--;
                }
                if (strcmp(mp, "/") == 0) continue;

                const char *slash = strrchr(mp, '/');
                if (!slash) continue;

                char parent[64];
                const char *child = slash + 1;
                if (!child[0]) continue;
                if (strchr(child, '/')) continue; /* must be direct child */

                if (slash == mp) {
                        parent[0] = '/';
                        parent[1] = '\0';
                } else {
                        size_t plen = (size_t)(slash - mp);
                        if (plen >= sizeof(parent)) plen = sizeof(parent) - 1;
                        memcpy(parent, mp, plen);
                        parent[plen] = '\0';
                }

                if (strcmp(parent, dir) != 0) continue;

                /* de-dup */
                int dup = 0;
                for (int j = 0; j < out; j++) {
                        if (strncmp(names[j], child, 64) == 0) { dup = 1; break; }
                }
                if (dup) continue;

                strncpy(names[out], child, 63);
                names[out][63] = '\0';
                out++;
        }
        return out;
}

int fs_get_mount_children(const char *dir_path, char names[][64], int max_count) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int result = fs_get_mount_children_locked(dir_path, names, max_count);
        ns_mount_table_unlock(flags);
        return result;
}

static void fs_ensure_ramfs_mountpoint_dir(const char *path) {
        if (!path || path[0] != '/') return;
        char tmp[64];
        size_t len = strlen(path);
        if (len == 0) return;
        if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;

        memcpy(tmp, path, len);
        tmp[len] = '\0';

        // drop trailing slashes (except for "/")
        while (len > 1 && tmp[len - 1] == '/') {
                tmp[len - 1] = '\0';
                len--;
        }

        // create intermediate prefixes: /a, /a/b, ... 
        for (size_t i = 1; i < len; i++) {
                if (tmp[i] == '/') {
                        tmp[i] = '\0';
                        (void)ramfs_mkdir(tmp);
                        tmp[i] = '/';
                }
        }

        (void)ramfs_mkdir(tmp);
}

/* Linux: mount "/" covers every absolute path. The old check required
 * path[mp_len] to be '\0' or '/', so path[1] on "/var/..." is 'v' and
 * overlay on "/" never matched. Then fs_create_file fell through to
 * ramfs_create, which cannot see squashfs-only parents and returns -2
 * (ENOENT) — apt's mkstemp(/var/cache/apt/srcpkgcache.bin.XXXXXX). */
static int fs_mount_covers_path(const char *path, size_t path_len,
                                const char *mp, size_t mp_len)
{
        if (!path || !mp || path_len < mp_len)
                return 0;
        if (strncmp(path, mp, mp_len) != 0)
                return 0;
        if (mp_len == 1 && mp[0] == '/')
                return path[0] == '/';
        return path[mp_len] == '\0' || path[mp_len] == '/';
}

static struct fs_driver *fs_match_mount_locked(const char *path) {
        if (!path) return NULL;
        size_t path_len = strlen(path);
        struct fs_driver *best = NULL;
        size_t best_len = 0;
        for (int i = 0; i < g_mount_count; i++) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver) continue;
                if (!fs_mount_covers_path(path, path_len, m->path, m->path_len))
                        continue;
                if (m->path_len >= best_len) {
                        best = m->driver;
                        best_len = m->path_len;
                }
        }
        return best;
}

static struct fs_driver *fs_match_mount(const char *path) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        struct fs_driver *driver = fs_match_mount_locked(path);
        ns_mount_table_unlock(flags);
        return driver;
}

/* Public wrapper to get mounted driver for a given path */
struct fs_driver *fs_get_mount_driver(const char *path) {
        return fs_match_mount(path);
}

static struct fs_driver *fs_get_mount_driver_exact_locked(const char *path) {
        if (!path) return NULL;
        size_t len = strlen(path);
        while (len > 1 && path[len - 1] == '/')
                len--;
        for (int i = g_mount_count - 1; i >= 0; i--) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver) continue;
                if (m->path_len != len) continue;
                if (strncmp(m->path, path, len) == 0)
                        return m->driver;
        }
        return NULL;
}

struct fs_driver *fs_get_mount_driver_exact(const char *path) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        struct fs_driver *driver = fs_get_mount_driver_exact_locked(path);
        ns_mount_table_unlock(flags);
        return driver;
}

static int fs_get_mount_index_locked(const char *path) {
        if (!path) return -1;
        size_t path_len = strlen(path);
        size_t best_len = 0;
        int best = -1;
        for (int i = 0; i < g_mount_count; i++) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver) continue;
                if (!fs_mount_covers_path(path, path_len, m->path, m->path_len))
                        continue;
                if (m->path_len >= best_len) {
                        best_len = m->path_len;
                        best = i;
                }
        }
        return best;
}

int fs_get_mount_index(const char *path) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int index = fs_get_mount_index_locked(path);
        ns_mount_table_unlock(flags);
        return index;
}

uint64_t fs_get_mount_device(const char *path) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int index = fs_get_mount_index_locked(path);
        uint64_t device = index >= 0 ? g_mounts[index].device : 0;
        ns_mount_table_unlock(flags);
        return device;
}

struct fs_mount_ref *fs_get_mount_ref(const char *path, uint64_t *device) {
        unsigned long flags;
        struct fs_mount_ref *ref = NULL;
        if (device) *device = 0;
        ns_mount_table_lock(&flags);
        int index = fs_get_mount_index_locked(path);
        if (index >= 0) {
                ref = g_mounts[index].object;
                if (ref && fs_mount_ref_get(ref) != 0) ref = NULL;
                if (ref && device) *device = g_mounts[index].device;
        }
        ns_mount_table_unlock(flags);
        return ref;
}

struct fs_mount_ref *fs_get_mount_ref_by_device(const char *path, uint64_t device) {
        if (!path || !device) return NULL;
        size_t len = strlen(path);
        while (len > 1 && path[len - 1] == '/') len--;
        unsigned long flags;
        struct fs_mount_ref *ref = NULL;
        ns_mount_table_lock(&flags);
        for (int i = g_mount_count - 1; i >= 0; i--) {
                struct mount_entry *m = &g_mounts[i];
                if (m->driver && m->object && m->device == device &&
                    m->path_len == len && memcmp(m->path, path, len) == 0) {
                        if (fs_mount_ref_get(m->object) == 0)
                                ref = m->object;
                        break;
                }
        }
        ns_mount_table_unlock(flags);
        return ref;
}

/* helper: returns true if file is associated with driver 'drv'.
   file->fs_private may point to drv->driver_data or to drv itself.
   Never treat NULL==NULL as a match: pipe ends and unset mounts must not
   be claimed by drivers with driver_data==NULL (ext2). */
static int fs_file_matches_driver(const struct fs_driver *drv, const struct fs_file *file) {
        if (!drv || !file || !file->fs_private) return 0;
        if (file->type == FS_TYPE_PIPE || file->type == FS_TYPE_SOCKET)
                return 0;
        if (file->fs_private == drv->driver_data) return 1;
        if (file->fs_private == (void*)drv) return 1;
        return 0;
}

struct fs_driver *fs_get_file_driver(const struct fs_file *file) {
        if (!file) return NULL;
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (fs_file_matches_driver(drv, file))
                        return drv;
        }
        return NULL;
}

int fs_sync_file(struct fs_file *file) {
        struct fs_driver *driver = fs_get_file_driver(file);
        if (!driver || !driver->ops || !driver->ops->sync)
                return -95; /* EOPNOTSUPP */
        return driver->ops->sync(file);
}

int fs_open_truncate_is_noop(const struct fs_file *file) {
        if (!file) return 0;
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!fs_file_matches_driver(drv, file)) continue;
                const char *name = (drv->ops) ? drv->ops->name : NULL;
                if (!name) return 0;
                return strcmp(name, "procfs") == 0 ||
                       strcmp(name, "sysfs") == 0 ||
                       strcmp(name, "devfs") == 0;
        }
        return 0;
}

static int fs_get_mount_path_locked(const struct fs_driver *drv, char *out, size_t outlen) {
        if (!drv || !out || outlen == 0) return -1;
        for (int i = 0; i < g_mount_count; i++) {
                if (g_mounts[i].driver == drv) {
                        size_t len = g_mounts[i].path_len;
                        if (len >= outlen) return -1;
                        memcpy(out, g_mounts[i].path, len);
                        out[len] = '\0';
                        return 0;
                }
        }
        return -1;
}

int fs_get_mount_path(const struct fs_driver *drv, char *out, size_t outlen) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int result = fs_get_mount_path_locked(drv, out, outlen);
        ns_mount_table_unlock(flags);
        return result;
}

/* Return the mount prefix that best matches the provided path (longest match).
   Writes prefix into out (null-terminated). Returns 0 on success, -1 if none. */
static int fs_get_matching_mount_prefix_locked(const char *path, char *out, size_t outlen) {
        if (!path || !out || outlen == 0) return -1;
        size_t path_len = strlen(path);
        size_t best_len = 0;
        const char *best = NULL;
        for (int i = 0; i < g_mount_count; i++) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver) continue;
                if (!fs_mount_covers_path(path, path_len, m->path, m->path_len))
                        continue;
                if (m->path_len > best_len) {
                        best_len = m->path_len;
                        best = m->path;
                }
        }
        if (!best) return -1;
        if (best_len >= outlen) return -1;
        memcpy(out, best, best_len);
        out[best_len] = '\0';
        return 0;
}

int fs_get_matching_mount_prefix(const char *path, char *out, size_t outlen) {
        unsigned long flags;
        ns_mount_table_lock(&flags);
        int result = fs_get_matching_mount_prefix_locked(path, out, outlen);
        ns_mount_table_unlock(flags);
        return result;
}

int fs_register_driver(struct fs_driver *drv) {
        if (!drv || !drv->ops) return -1;
        for (int i = 0; i < g_drivers_count; i++) {
                if (g_drivers[i] == drv)
                        return 0; /* already registered */
        }
        if (g_drivers_count >= MAX_FS_DRIVERS) return -1;
        g_drivers[g_drivers_count++] = drv;
        return 0;
}

int fs_unregister_driver(struct fs_driver *drv) {
        for (int i = 0; i < g_drivers_count; i++) {
                if (g_drivers[i] == drv) {
                        for (int j = i; j + 1 < g_drivers_count; j++) g_drivers[j] = g_drivers[j+1];
                        g_drivers[--g_drivers_count] = NULL;
                        return 0;
                }
        }
        return -1;
}

int fs_mount_with_ref(const char *path, struct fs_driver *drv, struct fs_mount_ref *ref) {
        if (!path || !drv || (ref && !ref->release)) return -1;
        size_t len = strlen(path);
        if (len == 0 || len >= sizeof(g_mounts[0].path)) return -1;
        /* Directory creation can call into VFS; do not hold the namespace lock. */
        fs_ensure_ramfs_mountpoint_dir(path);
        uint64_t device = fs_new_mount_device();
        if (!device) return -1;
        unsigned long lock_flags;
        ns_mount_table_lock(&lock_flags);
        /* A flat namespace table cannot represent hidden descendant trees.
         * Refuse an overmount of an existing mount with descendants. */
        int existing = 0;
        for (int i = 0; i < g_mount_count; i++) {
                if (g_mounts[i].driver && g_mounts[i].path_len == len &&
                    strcmp(g_mounts[i].path, path) == 0)
                        existing = 1;
        }
        if (existing)
                for (int i = 0; i < g_mount_count; i++)
                        if (g_mounts[i].driver && g_mounts[i].path_len > len &&
                            strncmp(g_mounts[i].path, path, len) == 0 &&
                            (len == 1 || g_mounts[i].path[len] == '/'))
                                goto fail;
        if (g_mount_count >= MAX_FS_MOUNTS) goto fail;
        if (fs_mount_ref_attach(ref) != 0) goto fail;

        strcpy(g_mounts[g_mount_count].path, path);
        g_mounts[g_mount_count].path_len = len;
        g_mounts[g_mount_count].driver = drv;
        g_mounts[g_mount_count].refs = 1;
        g_mounts[g_mount_count].device = device;
        g_mounts[g_mount_count].object = ref;
        g_mounts[g_mount_count].flags = 0;
        g_mounts[g_mount_count].bind_directory = 0;
        g_mounts[g_mount_count].bind_source[0] = '\0';
        g_mounts[g_mount_count].source[0] = '\0';
        g_mount_count++;
        ns_mount_table_unlock(lock_flags);
        return 0;
fail:
        ns_mount_table_unlock(lock_flags);
        return -1;
}

int fs_mount(const char *path, struct fs_driver *drv) {
        return fs_mount_with_ref(path, drv, NULL);
}

int fs_bind_mount_file(const char *source, const char *target) {
        if (!source || !target ||
            strlen(source) >= sizeof(g_mounts[0].bind_source) ||
            strlen(target) >= sizeof(g_mounts[0].path))
                return -1;

        int same_path = strcmp(source, target) == 0;
        struct fs_driver *existing = fs_get_mount_driver_exact(target);
        if (same_path && existing)
                return 0; /* bind/remount an already-mounted path, e.g. / */
        if (existing)
                return -1;
        if (fs_private_source_denied(source)) return -1;

        struct stat src_stat, dst_stat;
        if (vfs_stat(source, &src_stat) != 0 || vfs_stat(target, &dst_stat) != 0)
                return -1;
        mode_t src_type = src_stat.st_mode & 0170000u;
        mode_t dst_type = dst_stat.st_mode & 0170000u;
        if ((src_type != S_IFREG && src_type != S_IFDIR &&
             src_type != S_IFCHR && src_type != S_IFBLK) || src_type != dst_type)
                return -1;
        uint64_t source_flags = fs_mount_flags(source);
        char resolved_source[512];
        if (fs_translate_mount_path(source, resolved_source, sizeof(resolved_source)) != 0 ||
            strlen(resolved_source) >= sizeof(g_mounts[0].bind_source))
                return -1;
        source = resolved_source;

        /* Keep the source backing file, not a snapshot: writes via either path
         * must reach the same inode (notably /run/machine-id -> /etc/machine-id). */
        struct fs_driver *drv = fs_get_mount_driver(source);
        if (!drv)
                return -1;
        uint64_t device = fs_new_mount_device();
        if (!device) return -1;
        unsigned long lock_flags;
        ns_mount_table_lock(&lock_flags);
        if (g_mount_count >= MAX_FS_MOUNTS || fs_get_mount_driver_exact_locked(target) ||
            fs_match_mount_locked(source) != drv) {
                ns_mount_table_unlock(lock_flags);
                return -1;
        }
        int source_mount = fs_get_mount_index_locked(source);
        if (source_mount >= 0 && g_mounts[source_mount].object) {
                ns_mount_table_unlock(lock_flags);
                return -1; /* bind of a managed mount needs independent pinning */
        }
        for (int i = 0; i < g_mount_count; i++) {
                if (g_mounts[i].bind_source[0] && strcmp(g_mounts[i].path, source) == 0) {
                        ns_mount_table_unlock(lock_flags);
                        return -1; /* avoid recursive bind resolution */
                }
        }

        struct mount_entry *m = &g_mounts[g_mount_count++];
        strcpy(m->path, target);
        m->path_len = strlen(target);
        m->driver = drv;
        m->refs = 1;
        m->device = device;
        m->object = NULL;
        m->flags = source_flags;
        m->bind_directory = src_type == S_IFDIR;
        strcpy(m->bind_source, source);
        strncpy(m->source, source, sizeof(m->source) - 1);
        m->source[sizeof(m->source) - 1] = '\0';
        ns_mount_table_unlock(lock_flags);
        return 0;
}

int fs_bind_mount_dir(const char *source, const char *target, uint64_t flags)
{
        struct stat src, dst;
        if (!source || !target || strlen(source) >= sizeof(g_mounts[0].bind_source) ||
            strlen(target) >= sizeof(g_mounts[0].path) ||
            fs_get_mount_driver_exact(target))
                return -1;
        if (fs_private_source_denied(source)) return -1;
        if (vfs_stat(source, &src) != 0 || vfs_stat(target, &dst) != 0 ||
            (src.st_mode & 0170000u) != S_IFDIR ||
            (dst.st_mode & 0170000u) != S_IFDIR)
                return -1;
        uint64_t source_flags = fs_mount_flags(source);
        char resolved_source[512];
        if (fs_translate_mount_path(source, resolved_source, sizeof(resolved_source)) != 0 ||
            strlen(resolved_source) >= sizeof(g_mounts[0].bind_source))
                return -1;
        source = resolved_source;
        struct fs_driver *drv = fs_get_mount_driver(source);
        if (!drv) return -1;
        if (strncmp(source, target, strlen(target)) == 0 &&
            (source[strlen(target)] == '/' || source[strlen(target)] == '\0'))
                return -1; /* prohibit direct recursive bind trees */
        fs_ensure_ramfs_mountpoint_dir(target);
        uint64_t device = fs_new_mount_device();
        if (!device) return -1;
        unsigned long lock_flags;
        ns_mount_table_lock(&lock_flags);
        if (g_mount_count >= MAX_FS_MOUNTS || fs_get_mount_driver_exact_locked(target) ||
            fs_match_mount_locked(source) != drv) {
                ns_mount_table_unlock(lock_flags);
                return -1;
        }
        int source_mount = fs_get_mount_index_locked(source);
        if (source_mount >= 0 && g_mounts[source_mount].object) {
                ns_mount_table_unlock(lock_flags);
                return -1;
        }
        struct mount_entry *m = &g_mounts[g_mount_count++];
        memset(m, 0, sizeof(*m));
        strcpy(m->path, target);
        m->path_len = strlen(target);
        m->driver = drv;
        m->refs = 1;
        m->device = device;
        m->object = NULL;
        m->flags = source_flags | flags;
        m->bind_directory = 1;
        strcpy(m->bind_source, source);
        strncpy(m->source, source, sizeof(m->source) - 1);
        m->source[sizeof(m->source) - 1] = '\0';
        ns_mount_table_unlock(lock_flags);
        return 0;
}

static int fs_mount_path_contains(const char *parent, size_t parent_len,
                                  const char *path, size_t path_len)
{
        return path_len >= parent_len &&
               memcmp(parent, path, parent_len) == 0 &&
               (path_len == parent_len || parent_len == 1 || path[parent_len] == '/');
}

int fs_mount_move(const char *source, const char *target)
{
        struct stat src, dst;
        size_t src_len, dst_len;
        int source_found = 0;
        struct fs_mount_ref *removed[MAX_FS_MOUNTS];
        int removed_count = 0;

        if (!source || !target || source[0] != '/' || target[0] != '/' ||
            strcmp(source, target) == 0 || strcmp(source, "/") == 0 ||
            strcmp(target, "/") == 0)
                return -1;
        src_len = strlen(source);
        dst_len = strlen(target);
        if (src_len >= sizeof(g_mounts[0].path) ||
            dst_len >= sizeof(g_mounts[0].path))
                return -1;
        if (fs_mount_path_contains(source, src_len, target, dst_len) ||
            fs_mount_path_contains(target, dst_len, source, src_len))
                return -1; /* do not create a recursive mount tree */
        if (vfs_stat(source, &src) != 0 || vfs_stat(target, &dst) != 0 ||
            (src.st_mode & 0170000u) != S_IFDIR ||
            (dst.st_mode & 0170000u) != S_IFDIR)
                return -1;

        unsigned long lock_flags;
        ns_mount_table_lock(&lock_flags);
        for (int i = 0; i < g_mount_count; i++) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver) continue;
                size_t ml = m->path_len;
                if (!fs_mount_path_contains(source, src_len, m->path, ml))
                        continue;
                size_t suffix_len = ml - src_len;
                if (dst_len + suffix_len >= sizeof(m->path))
                        goto fail;
                if (ml == src_len) source_found = 1;
        }
        if (!source_found)
                goto fail; /* MS_MOVE source must be a mountpoint */

        /* Moving a stack needs mount-tree identity, not just path renaming.
         * Likewise, do not discard a stacked destination. */
        for (int i = 0; i < g_mount_count; i++) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver ||
                    (!fs_mount_path_contains(source, src_len, m->path, m->path_len) &&
                     !fs_mount_path_contains(target, dst_len, m->path, m->path_len)))
                        continue;
                for (int j = i + 1; j < g_mount_count; j++)
                        if (g_mounts[j].driver && g_mounts[j].path_len == m->path_len &&
                            memcmp(g_mounts[j].path, m->path, m->path_len) == 0)
                                goto fail;
        }

        /* Moving over a mounted target hides that target tree. The destination
         * tree is removed from this namespace table before source descendants
         * are renamed; sibling namespaces have independent tables. */
        for (int i = 0; i < g_mount_count; ) {
                struct mount_entry *m = &g_mounts[i];
                if (m->driver && fs_mount_path_contains(target, dst_len,
                                                        m->path, m->path_len)) {
                        if (m->object) {
                                fs_mount_ref_detach(m->object);
                                removed[removed_count++] = m->object;
                        }
                        for (int j = i + 1; j < g_mount_count; j++)
                                g_mounts[j - 1] = g_mounts[j];
                        g_mount_count--;
                        memset(&g_mounts[g_mount_count], 0, sizeof(g_mounts[g_mount_count]));
                        continue;
                }
                i++;
        }
        for (int i = 0; i < g_mount_count; i++) {
                struct mount_entry *m = &g_mounts[i];
                if (!m->driver || !fs_mount_path_contains(source, src_len,
                                                           m->path, m->path_len))
                        continue;
                char moved[sizeof(m->path)];
                size_t suffix_len = m->path_len - src_len;
                memcpy(moved, target, dst_len);
                memcpy(moved + dst_len, m->path + src_len, suffix_len);
                moved[dst_len + suffix_len] = '\0';
                memcpy(m->path, moved, dst_len + suffix_len + 1);
                m->path_len = dst_len + suffix_len;
        }
        ns_mount_table_unlock(lock_flags);
        for (int i = 0; i < removed_count; i++)
                fs_mount_ref_put(removed[i]);
        return 0;
fail:
        ns_mount_table_unlock(lock_flags);
        return -1;
}

int fs_mount_private_tmpfs(const char *target, uint32_t mnt_ns, uint32_t serial,
                           mode_t mode)
{
        char run_backing[512], source[512];
        struct stat target_stat;
        if (!target || !mnt_ns || !serial)
                return -1;
        if (vfs_stat(target, &target_stat) != 0 ||
            (target_stat.st_mode & 0170000u) != S_IFDIR)
                return -1;
        if (fs_translate_mount_path("/run", run_backing, sizeof(run_backing)) != 0)
                return -1;
        size_t run_len = strlen(run_backing);
        int n = snprintf(source, sizeof(source), "%s%s.axon-private-tmpfs-%08x-%08x",
                         run_backing,
                         run_len && run_backing[run_len - 1] == '/' ? "" : "/",
                         mnt_ns, serial);
        if (n < 0 || (size_t)n >= sizeof(source)) return -1;
        if (ramfs_mkdir(source) != 0 || ramfs_chmod(source, mode & 07777u) != 0) {
                (void)ramfs_remove(source);
                return -1;
        }
        fs_ensure_ramfs_mountpoint_dir(target);
        uint64_t device = fs_new_mount_device();
        if (!device) {
                (void)ramfs_remove(source);
                return -1;
        }
        unsigned long lock_flags;
        ns_mount_table_lock(&lock_flags);
        struct fs_driver *driver = fs_match_mount_locked(source);
        struct fs_driver *covered = fs_get_mount_driver_exact_locked(target);
        int source_mount = fs_get_mount_index_locked(source);
        if (!driver || g_mount_count >= MAX_FS_MOUNTS ||
            (source_mount >= 0 && g_mounts[source_mount].object) ||
            (covered && (!covered->ops || !covered->ops->name ||
                         strcmp(covered->ops->name, "autofs") != 0))) {
                goto fail;
        }
        /* As in fs_mount(), a flat mount table cannot hide descendants. */
        if (covered) {
                size_t len = strlen(target);
                for (int i = 0; i < g_mount_count; i++) {
                        struct mount_entry *m = &g_mounts[i];
                        if (m->driver && m->path_len > len &&
                            strncmp(m->path, target, len) == 0 &&
                            (len == 1 || m->path[len] == '/')) {
                                goto fail;
                        }
                }
        }
        struct mount_entry *m = &g_mounts[g_mount_count++];
        memset(m, 0, sizeof(*m));
        strcpy(m->path, target);
        m->path_len = strlen(target);
        m->driver = driver;
        m->refs = 1;
        m->device = device;
        m->bind_directory = 1;
        if (strlen(source) >= sizeof(m->bind_source)) {
                g_mount_count--;
                goto fail;
        }
        strcpy(m->bind_source, source);
        strcpy(m->source, "tmpfs");
        ns_mount_table_unlock(lock_flags);
        return 0;
fail:
        ns_mount_table_unlock(lock_flags);
        (void)ramfs_remove(source);
        return -1;
}

int fs_mkdir(const char *path) {
        if (!path) return -1;
        if (fs_private_source_denied(path)) return -1;
        /* mkdir("name/") creates name just like mkdir("name"). Resolve the
         * actual parent, not the as-yet nonexistent leaf as a directory. */
        char input[512];
        size_t input_len = strlen(path);
        if (input_len == 0 || input_len >= sizeof(input)) return -1;
        memcpy(input, path, input_len + 1);
        while (input_len > 1 && input[input_len - 1] == '/')
                input[--input_len] = '\0';
        char normalized[512];
        if (fs_resolve_parent_path(input, normalized, sizeof(normalized)) != 0)
                return -1;
        path = normalized;
        /* A mountpoint itself already exists, even when the mounted driver's
         * mkdir cannot create its own root. unsquashfs -f relies on EEXIST. */
        if (fs_get_mount_driver_exact(path))
                return -4;
        if (fs_mount_is_readonly(path)) return -30; /* EROFS */
        char backing[512];
        if (fs_translate_mount_path(path, backing, sizeof(backing)) != 0) return -1;
        path = backing;
        struct fs_driver *mount_drv = fs_match_mount(path);
        if (mount_drv && mount_drv->ops && mount_drv->ops->mkdir) {
                int r = mount_drv->ops->mkdir(path);
                if (r == 0) {
                        inotify_notify_entry(normalized, 0x40000100u, 0); /* IN_CREATE | IN_ISDIR */
                        return 0;
                }
                if (r < 0) return r;
        }

        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops || !drv->ops->mkdir) continue;
                int r = drv->ops->mkdir(path);
                if (r == 0) {
                        inotify_notify_entry(normalized, 0x40000100u, 0);
                        return 0;
                }
                if (r < 0 && r != -1) return r;
        }
        return -1;
}

int fs_unmount(const char *path) {
        if (!path) return -1;
        unsigned long lock_flags;
        ns_mount_table_lock(&lock_flags);
        for (int i = g_mount_count - 1; i >= 0; i--) {
                if (strcmp(g_mounts[i].path, path) == 0) {
                        /* Do not expose a covered layer with its top layer's
                         * descendants still attached to the same flat paths. */
                        int covered = 0;
                        for (int j = 0; j < i; j++)
                                if (g_mounts[j].driver &&
                                    strcmp(g_mounts[j].path, path) == 0)
                                        covered = 1;
                        if (covered)
                                for (int j = 0; j < g_mount_count; j++)
                                        if (g_mounts[j].driver &&
                                            g_mounts[j].path_len > g_mounts[i].path_len &&
                                            strncmp(g_mounts[j].path, path, g_mounts[i].path_len) == 0 &&
                                            (g_mounts[i].path_len == 1 ||
                                             g_mounts[j].path[g_mounts[i].path_len] == '/'))
                                                goto fail;
                        if (g_mounts[i].refs > 1) {
                                g_mounts[i].refs--;
                                ns_mount_table_unlock(lock_flags);
                                return 0;
                        }
                        struct fs_mount_ref *object = g_mounts[i].object;
                        fs_mount_ref_detach(object);
                        // remove this mount by shifting remaining entries
                        for (int j = i; j + 1 < g_mount_count; j++) g_mounts[j] = g_mounts[j+1];
                        // clear last
                        g_mounts[--g_mount_count].driver = NULL;
                        g_mounts[g_mount_count].path[0] = '\0';
                        g_mounts[g_mount_count].path_len = 0;
                        g_mounts[g_mount_count].refs = 0;
                        g_mounts[g_mount_count].bind_source[0] = '\0';
                        g_mounts[g_mount_count].source[0] = '\0';
                        g_mounts[g_mount_count].object = NULL;
                        ns_mount_table_unlock(lock_flags);
                        fs_mount_ref_put(object);
                        return 0;
                }
        }
fail:
        ns_mount_table_unlock(lock_flags);
        return -1;
}

static int fs_file_mark_opened(struct fs_file *file) {
        if (!file) return -9;
        if (file->path && !__atomic_load_n(&file->mount_device, __ATOMIC_ACQUIRE)) {
                uint64_t device = fs_get_mount_device(file->path);
                uint64_t unset = 0;
                if (device)
                        __atomic_compare_exchange_n(&file->mount_device, &unset, device,
                                                    0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
        /* Some drivers return a fresh handle with a zero refcount; others
         * (notably /dev/fd) return an already referenced, shared handle.
         * Never mix a plain access here with fs_file_get/free's atomics.
         * The caller must already own the returned handle; this does not
         * make an unprotected descriptor-table lookup safe. */
        int refs = __atomic_load_n(&file->refcount, __ATOMIC_ACQUIRE);
        while (refs < 1 &&
               !__atomic_compare_exchange_n(&file->refcount, &refs, 1, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                ;
        int rc = fs_file_account(file);
        thread_t *t = thread_current();
        if (rc < 0 && t) t->fs_open_error = -rc;
        return rc;
}

struct fs_file *fs_open_nofollow(const char *path) {
        thread_t *caller = thread_current();
        if (caller) caller->fs_open_error = 0;
        if (!path) return NULL;
        if (fs_private_source_denied(path)) return NULL;
        char logical[4096];
        char backing[4096];
        size_t logical_len = strlen(path);
        if (logical_len >= sizeof(logical)) return NULL;
        memcpy(logical, path, logical_len + 1);
        unsigned int rewalks = 0;
rewalk_mount:
        if (fs_translate_mount_path(logical, backing, sizeof(backing)) != 0)
                return NULL;
        path = backing;
        struct fs_driver *mount_drv = fs_match_mount(path);
        if (mount_drv && mount_drv->ops && mount_drv->ops->open) {
                struct fs_file *file = NULL;
                int rr = mount_drv->ops->open(path, &file);

                if (rr == -11 && mount_drv->ops->open_rewalk_eagain) {
                        if (++rewalks <= 8) goto rewalk_mount;
                        if (caller) caller->fs_open_error = 40; /* ELOOP */
                        return NULL;
                }
                if (rr == 0 && file) {
                        if (!file->fs_private) file->fs_private = (void*)mount_drv;
                        if (fs_file_set_user_path(file, logical) != 0) {
                                fs_file_free(file);
                                return NULL;
                        }
                        if (fs_file_mark_opened(file) != 0) { fs_file_free(file); return NULL; }
                        return file;
                }

                if (caller && mount_drv->ops->open_returns_errno &&
                    rr < -1 && rr >= -4095)
                        caller->fs_open_error = -rr;
                return NULL;
        }
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops || !drv->ops->open) continue;

                struct fs_file *file = NULL;
                int r = drv->ops->open(path, &file);

                if (r == 0 && file) {
                        struct fs_driver *m = fs_match_mount(path);

                        if (m && m->ops && m->ops->open) {
                                struct fs_file *mount_file = NULL;
                                        if (m->ops->open(path, &mount_file) == 0 && mount_file) {
                                                if (!mount_file->fs_private) mount_file->fs_private = (void*)m;
                                                if (fs_file_set_user_path(mount_file, logical) != 0) {
                                                        fs_file_free(file);
                                                        fs_file_free(mount_file);
                                                        return NULL;
                                                }

                                        if (fs_file_mark_opened(file) != 0) {
                                                if (mount_file->refcount < 1) mount_file->refcount = 1;
                                                fs_file_free(file); fs_file_free(mount_file); return NULL;
                                        }
                                        fs_file_free(file);
                                        if (fs_file_mark_opened(mount_file) != 0) { fs_file_free(mount_file); return NULL; }
                                        return mount_file;
                                }
                        }
                        if (!file->fs_private) file->fs_private = (void*)drv;
                        if (fs_file_set_user_path(file, logical) != 0) {
                                fs_file_free(file);
                                return NULL;
                        }
                        if (fs_file_mark_opened(file) != 0) { fs_file_free(file); return NULL; }
                        return file;
                }
                if (r < 0 && r != -1) {
                        if (caller && drv->ops->open_returns_errno && r >= -4095)
                                caller->fs_open_error = -r;
                        return NULL;
                }
        }
        return NULL;
}

static int fs_readlink_no_resolve(const char *path, char *out, size_t out_cap, size_t *out_len) {
        if (!path || !out || out_cap == 0) return -1;
        struct fs_file *lf = fs_open_nofollow(path);
        if (!lf) return -1;
        struct stat st;
        int sr = vfs_fstat(lf, &st);
        if (sr != 0 || ((st.st_mode & S_IFLNK) != S_IFLNK)) {
                fs_file_free(lf);
                return -1;
        }
        size_t sz = (size_t)lf->size;
        if (sz == 0) { fs_file_free(lf); return -1; }
        /* Truncating here would resolve a different pathname. Unlike
         * readlink(2), this helper must obtain the complete target. */
        if (sz >= out_cap) { fs_file_free(lf); return -1; }
        ssize_t rr = fs_read(lf, out, sz, 0);
        fs_file_free(lf);
        if (rr <= 0 || (size_t)rr != sz) return -1;
        out[(size_t)rr] = '\0';
        if (out_len) *out_len = (size_t)rr;
        return 0;
}

/* Normalize an absolute path:
   - collapse repeated '/'
   - remove '.' components
   - resolve '..' components (without going above '/')
   Returns newly allocated string (caller must kfree), or NULL on OOM. */
static char *fs_normalize_abs_path(const char *in) {
        if (!in) return NULL;
        if (in[0] != '/') {
                /* only absolute supported here */
                char *cp = (char*)kmalloc(strlen(in) + 1);
                if (cp) strcpy(cp, in);
                return cp;
        }
        const char *parts[96];
        size_t plen[96];
        int pc = 0;
        const char *p = in;
        while (*p) {
                while (*p == '/') p++;
                if (!*p) break;
                const char *seg = p;
                while (*p && *p != '/') p++;
                size_t len = (size_t)(p - seg);
                if (len == 0) continue;
                if (len == 1 && seg[0] == '.') {
                        /* skip */
                } else if (len == 2 && seg[0] == '.' && seg[1] == '.') {
                        if (pc > 0) pc--;
                } else {
                        if (pc >= (int)(sizeof(parts)/sizeof(parts[0])))
                                return NULL;
                        parts[pc] = seg;
                        plen[pc] = len;
                        pc++;
                }
        }
        /* compute size */
        size_t out_len = 1; /* leading '/' */
        for (int i = 0; i < pc; i++) out_len += plen[i] + 1;
        if (out_len < 2) out_len = 2;
        char *out = (char*)kmalloc(out_len);
        if (!out) return NULL;
        size_t w = 0;
        out[w++] = '/';
        for (int i = 0; i < pc; i++) {
                if (w > 1 && out[w - 1] != '/') out[w++] = '/';
                memcpy(out + w, parts[i], plen[i]);
                w += plen[i];
                out[w] = '\0';
                if (i + 1 < pc) out[w++] = '/';
        }
        if (w == 0) { out[0] = '/'; w = 1; }
        out[w] = '\0';
        return out;
}

/* Resolve symlinks anywhere in the path (like a simplified realpath).
   - follows up to 16 symlinks
   - follows symlinks in intermediate components always
   - follows final symlink too (for open/exec)
   Returns newly allocated absolute path on success; caller must kfree(). */
static char *fs_resolve_symlinks(const char *path) {
        if (!path) return NULL;
        char *cur = (char*)kmalloc(strlen(path) + 1);
        if (!cur) return NULL;
        strcpy(cur, path);

        for (int depth = 0; depth < 16; depth++) {
                /* Walk prefixes: /a, /a/b, /a/b/c ... and detect first symlink. */
                if (cur[0] != '/') return cur;
                size_t len = strlen(cur);
                size_t i = 1;
                int restarted = 0;
                while (i < len) {
                        while (i < len && cur[i] == '/') i++;
                        if (i >= len) break;
                        size_t comp_end = i;
                        while (comp_end < len && cur[comp_end] != '/') comp_end++;

                        /* prefix = cur[0:comp_end] */
                        size_t prefix_len = comp_end;
                        char *prefix = (char*)kmalloc(prefix_len + 1);
                        if (!prefix) { kfree(cur); return NULL; }
                        memcpy(prefix, cur, prefix_len);
                        prefix[prefix_len] = '\0';

                        struct fs_file *pf = fs_open_nofollow(prefix);
                        if (!pf) {
                                /* A missing prefix must not expose link text as file data. */
                                kfree(prefix);
                                kfree(cur);
                                return NULL;
                        }
                        struct stat st;
                        int sr = vfs_fstat(pf, &st);
                        fs_file_free(pf);
                        if (sr != 0) {
                                kfree(prefix);
                                kfree(cur);
                                return NULL;
                        }

                        if ((st.st_mode & S_IFLNK) == S_IFLNK) {
                                /* read link target */
                                char target[512];
                                size_t tlen = 0;
                                if (fs_readlink_no_resolve(prefix, target, sizeof(target), &tlen) != 0) {
                                        kfree(prefix);
                                        kfree(cur);
                                        return NULL;
                                }

                                /* remaining path after this component (including leading slash if any) */
                                const char *rest = (comp_end < len) ? (cur + comp_end) : "";

                                /* build base path from target (absolute or relative-to-parent) */
                                char base[768];
                                if (target[0] == '/') {
                                        strncpy(base, target, sizeof(base) - 1);
                                        base[sizeof(base) - 1] = '\0';
                                } else {
                                        /* parent directory of prefix */
                                        const char *slash = strrchr(prefix, '/');
                                        size_t plen = slash ? (size_t)(slash - prefix) : 0;
                                        if (plen == 0) plen = 1;
                                        if (plen >= sizeof(base) - 2) {
                                                kfree(prefix);
                                                kfree(cur);
                                                return NULL;
                                        }
                                        memcpy(base, prefix, plen);
                                        base[plen] = '\0';
                                        if (plen == 1) { base[0] = '/'; base[1] = '\0'; }
                                        size_t bl = strlen(base);
                                        if (bl > 1 && base[bl - 1] == '/') base[bl - 1] = '\0';
                                        bl = strlen(base);
                                        if (bl + 1 < sizeof(base)) { base[bl] = '/'; base[bl + 1] = '\0'; }
                                        if (strlen(target) >= sizeof(base) - strlen(base)) {
                                                kfree(prefix);
                                                kfree(cur);
                                                return NULL;
                                        }
                                        strcat(base, target);
                                }

                                /* join base + rest */
                                size_t newcap = strlen(base) + strlen(rest) + 2;
                                char *newp = (char*)kmalloc(newcap);
                                if (!newp) { kfree(prefix); kfree(cur); return NULL; }
                                strcpy(newp, base);
                                if (rest[0]) {
                                        size_t bl = strlen(newp);
                                        if (bl > 0 && newp[bl - 1] == '/' && rest[0] == '/') {
                                                strncat(newp, rest + 1, newcap - strlen(newp) - 1);
                                        } else {
                                                strncat(newp, rest, newcap - strlen(newp) - 1);
                                        }
                                }

                                kfree(prefix);
                                kfree(cur);
                                /* normalize (handle ../ in symlink target) */
                                {
                                        char *norm = fs_normalize_abs_path(newp);
                                        kfree(newp);
                                        if (!norm) return NULL;
                                        cur = norm;
                                }
                                restarted = 1;
                                break; /* restart outer depth loop */
                        }

                        kfree(prefix);
                        i = comp_end;
                }
                if (!restarted) return cur;
        }
        /* Too many links: never return a partially resolved symlink. */
        kfree(cur);
        return NULL;
}

int fs_resolve_symlink_path(const char *path, char *out, size_t out_cap)
{
        if (!path || !out || out_cap == 0)
                return -1;
        char *resolved = fs_resolve_symlinks(path);
        if (!resolved)
                return -1;
        size_t len = strlen(resolved);
        if (len >= out_cap) {
                kfree(resolved);
                return -1;
        }
        memcpy(out, resolved, len + 1);
        kfree(resolved);
        return 0;
}

/* Resolve directory symlinks for dentry mutations, but leave the leaf alone.
 * For example, unlink("/bin/sh") must operate on /usr/bin/sh when /bin is
 * usr-merged, while unlinking a symlink itself must not follow that leaf. */
int fs_resolve_parent_path(const char *path, char *out, size_t out_cap) {
        size_t len, parent_len, base_len, resolved_len, joined_len, normalized_len;
        const char *slash, *base;
        char *parent, *resolved, *joined, *normalized;
        int trailing_slash;

        if (!path || !out || out_cap == 0)
                return -1;
        len = strlen(path);
        if (len == 0 || len >= out_cap)
                return -1;
        if (path[0] != '/') {
                memcpy(out, path, len + 1);
                return 0;
        }
        if (strcmp(path, "/") == 0) {
                memcpy(out, path, 2);
                return 0;
        }

        trailing_slash = path[len - 1] == '/';
        slash = strrchr(path, '/');
        if (!slash)
                return -1;
        parent_len = (slash == path) ? 1u : (size_t)(slash - path);
        base = slash + 1;
        base_len = len - (size_t)(base - path);
        parent = (char *)kmalloc(parent_len + 1);
        if (!parent)
                return -1;
        memcpy(parent, path, parent_len);
        parent[parent_len] = '\0';

        resolved = fs_resolve_symlinks(parent);
        kfree(parent);
        if (!resolved) {
                /* Let the underlying operation return the usual missing-parent
                 * error; this helper only rewrites parents it can resolve. */
                memcpy(out, path, len + 1);
                return 0;
        }
        resolved_len = strlen(resolved);
        if (resolved_len > (size_t)-1 - base_len - 2u) {
                kfree(resolved);
                return -1;
        }
        joined_len = resolved_len + base_len + 2u;
        joined = (char *)kmalloc(joined_len);
        if (!joined) {
                kfree(resolved);
                return -1;
        }
        memcpy(joined, resolved, resolved_len);
        size_t used = resolved_len;
        if (used == 0 || joined[used - 1] != '/')
                joined[used++] = '/';
        if (base_len) {
                memcpy(joined + used, base, base_len);
                used += base_len;
        }
        if (trailing_slash && used > 1 && joined[used - 1] != '/')
                joined[used++] = '/';
        joined[used] = '\0';
        kfree(resolved);

        normalized = fs_normalize_abs_path(joined);
        kfree(joined);
        if (!normalized)
                return -1;
        normalized_len = strlen(normalized);
        if (trailing_slash && normalized_len > 1 &&
            normalized[normalized_len - 1] != '/') {
                if (normalized_len + 1 >= out_cap) {
                        kfree(normalized);
                        return -1;
                }
                normalized[normalized_len++] = '/';
                normalized[normalized_len] = '\0';
        }
        if (normalized_len >= out_cap) {
                kfree(normalized);
                return -1;
        }
        memcpy(out, normalized, normalized_len + 1);
        kfree(normalized);
        return 0;
}

/* Try drivers in registration order. Drivers should return -1 if they do not handle the path. */
struct fs_file *fs_create_file(const char *path) {
        if (!path) return NULL;
        if (fs_private_source_denied(path)) return NULL;
        char normalized[512];
        if (fs_resolve_parent_path(path, normalized, sizeof(normalized)) != 0)
                return NULL;
        if (fs_mount_is_readonly(normalized)) {
                thread_t *caller = thread_current();
                if (caller) caller->fs_open_error = 30; /* EROFS */
                return NULL;
        }
        char backing[512];
        if (fs_translate_mount_path(normalized, backing, sizeof(backing)) != 0)
                return NULL;
        const char *logical = normalized;
        path = backing;
        struct fs_driver *mount_drv = fs_match_mount(path);
        if (mount_drv && mount_drv->ops && mount_drv->ops->create) {
                struct fs_file *file = NULL;
                if (mount_drv->ops->create(path, &file) == 0) {
                        if (file) {
                                file->refcount = 1;
                                if (fs_file_set_user_path(file, logical) != 0) {
                                        fs_file_free(file);
                                        return NULL;
                                }
                                file->mount_device = fs_get_mount_device(logical);
                        }
                        return file;
                }
                /* This mount owns the path. Do not fall through to ramfs_create:
                 * a squashfs-only parent makes ramfs return -2 and used to abort
                 * before overlay_create could copy-up the directory chain. */
                return NULL;
        }
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops || !drv->ops->create) continue;
                struct fs_file *file = NULL;
                int r = drv->ops->create(path, &file);
                if (r == 0 && file) {
                        /* driver should set file->fs_private to drv->driver_data if needed */
                        file->refcount = 1;
                        if (fs_file_set_user_path(file, logical) != 0) {
                                fs_file_free(file);
                                return NULL;
                        }
                        file->mount_device = fs_get_mount_device(logical);
                        return file;
                }
                if (r < 0 && r != -1) {
                        /* real error, stop */
                        return NULL;
                }
                /* r == -1 -> not handled, try next */
        }
        return NULL;
}

struct fs_file *fs_open(const char *path) {
        thread_t *caller = thread_current();
        if (caller) caller->fs_open_error = 0;
        if (!path) return NULL;
        int direct_miss = 0;

        /* Fast path: most paths have no symlinks. Try direct open first. */
        struct fs_file *f = fs_open_nofollow(path);
        if (f) {
                if (f->inode_kind_known && !f->is_symlink)
                        return f;  /* driver supplied the authoritative no-follow inode kind */
                if (f->inode_kind_known && f->is_symlink) {
                        fs_file_free(f);
                } else {
                        struct stat st;
                        int sr = vfs_fstat(f, &st);
                        if (sr == 0 && (st.st_mode & S_IFLNK) != S_IFLNK) {
                                f->inode_kind_known = 1;
                                return f;  /* regular file or dir, no resolution needed */
                        }
                        /* Symlink, or stat failed (driver didn't fill st_mode): resolve before returning.
                           ld.so open()+read() on an unresolved symlink reads the link text, not the ELF. */
                        fs_file_free(f);
                }
        } else {
                /* A driver that explicitly reports Linux errors may have
                 * blocked for a daemon response. Never repeat that request. */
                if (caller && caller->fs_open_error)
                        return NULL;
                direct_miss = 1;
        }

        char *resolved_path = fs_resolve_symlinks(path);
        if (!resolved_path) return NULL;
        /*
         * The exact path was already looked up above. If resolving prefixes
         * found no symlink and did not rewrite it, a second full overlay and
         * SquashFS lookup can only return the same ENOENT.
         */
        if (direct_miss && strcmp(resolved_path, path) == 0) {
                kfree(resolved_path);
                return NULL;
        }

        struct fs_file *result = NULL;
        struct fs_driver *mount_drv = fs_match_mount(resolved_path);
        if (mount_drv && mount_drv->ops && mount_drv->ops->open) {
                struct fs_file *file = NULL;
                int rr = mount_drv->ops->open(resolved_path, &file);
                if (rr == 0 && file) {
                        if (!file->fs_private) file->fs_private = (void*)mount_drv;
                        result = file;
                } else {
                        /* Path is under a mount; do not fall through so /dev returns devfs, not empty ramfs */
                        if (caller && mount_drv->ops->open_returns_errno &&
                            rr < -1 && rr >= -4095)
                                caller->fs_open_error = -rr;
                        kfree(resolved_path);
                        return NULL;
                }
        }

        if (!result) {
                for (int i = 0; i < g_drivers_count; i++) {
                        struct fs_driver *drv = g_drivers[i];
                        if (!drv || !drv->ops || !drv->ops->open) continue;
                        struct fs_file *file = NULL;
                        int r = drv->ops->open(resolved_path, &file);
                        if (r == 0 && file) {
                                if (!file->fs_private) file->fs_private = (void*)drv;
                                result = file;
                                break;
                        }
                        if (r < 0 && r != -1) {
                                if (caller && drv->ops->open_returns_errno && r >= -4095)
                                        caller->fs_open_error = -r;
                                break;
                        }
                }
        }

        if (fs_file_mark_opened(result) != 0) { fs_file_free(result); return NULL; }
        if (result) {
                struct stat st;
                if (vfs_fstat(result, &st) != 0 ||
                    (st.st_mode & 0170000u) == S_IFLNK) {
                        fs_file_free(result);
                        result = NULL;
                }
        }
        kfree(resolved_path);
        return result;
}

ssize_t fs_read(struct fs_file *file, void *buf, size_t size, size_t offset) {
        static int read_error_budget = 16;
        if (!file || !file->path) return -EIO;
        /* debug logging removed */
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops) continue;
                /* debug logging removed */
                if (!fs_file_matches_driver(drv, file)) continue;
                /* debug logging removed */
                if (!drv->ops->read) return -EIO;
                ssize_t rr = drv->ops->read(file, buf, size, offset);
                if (rr < 0 && rr == -1) return -EIO;
                return rr;
        }
        return -EIO;
}

ssize_t fs_write(struct fs_file *file, const void *buf, size_t size, size_t offset) {
        if (!file || !file->path) return -1;
        if (!file->is_memfd && fs_mount_is_readonly(file->path)) return -30; /* EROFS */
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops || !fs_file_matches_driver(drv, file)) continue;
                if (!drv->ops->write) return -1;
                return drv->ops->write(file, buf, size, offset);
        }
        return -1;
}

uint64_t fs_current_generation(struct fs_file *file) {
        if (!file) return 0;
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops || !fs_file_matches_driver(drv, file)) continue;
                if (drv->ops->current_generation)
                        return drv->ops->current_generation(file);
                break;
        }
        return file->backing_gen;
}

static void fs_file_bad_ref_debug(struct fs_file *file, int prev, void *caller) {
        thread_t *t = thread_current();
        kprintf("fs_file_free: refcount=%d f=%p path=%p caller=%p tid=%llu name=%s (skip)\n",
                prev, (void *)file, (void *)file->path, caller,
                (unsigned long long)(t ? t->tid : 0),
                t && t->name[0] ? t->name : "-");
}

void fs_file_get(struct fs_file *file) {
        if (!file) return;
        /* atomic: the same fs_file may be shared (dup / dev/fd/N) across CPUs */
        __atomic_add_fetch(&file->refcount, 1, __ATOMIC_ACQ_REL);
}

void fs_file_fd_open(struct fs_file *file) {
        if (!file) return;
        __atomic_add_fetch(&file->fd_refcount, 1, __ATOMIC_ACQ_REL);
}

int fs_file_fd_close(struct fs_file *file) {
        if (!file) return 0;
        int prev = __atomic_fetch_sub(&file->fd_refcount, 1, __ATOMIC_ACQ_REL);
        if (prev <= 0) {
                /* Keep a bookkeeping bug from wrapping into a live reference. */
                __atomic_store_n(&file->fd_refcount, 0, __ATOMIC_RELEASE);
                epoll_notify_file_closed(file);
                return 0;
        }
        int refs = prev - 1;
        if (refs == 0)
                epoll_notify_file_closed(file);
        return refs;
}

int fs_file_fd_count(const struct fs_file *file) {
        if (!file) return 0;
        return __atomic_load_n(&file->fd_refcount, __ATOMIC_ACQUIRE);
}

void fs_file_free(struct fs_file *file) {
        if (!file) return;
        /* reference-counted: decrement and only free when zero */
        int prev = __atomic_fetch_sub(&file->refcount, 1, __ATOMIC_ACQ_REL);
        if (prev > 1) return;
        if (prev < 1) {
#if !AXON_PRODUCTION
                static int warn_left = 8;
                if (warn_left-- > 0)
                        fs_file_bad_ref_debug(file, prev, __builtin_return_address(0));
#endif
                return;
        }
        /* prev == 1: last reference — we own the object from here on. */
        __atomic_store_n(&file->refcount, 0, __ATOMIC_RELAXED);
        fs_ofd_lock_release(file);
        ns_release_file(file);
        fs_file_unaccount(file);
        if (file->type == FS_TYPE_PIPE) {
                pipe_release_end(file);
                if (file->path)
                        kfree((void *)file->path);
                file->path = NULL;
                kfree(file);
                return;
        }
        if (file->type == FS_TYPE_SOCKET) {
                net_fs_file_destroy(file);
                return;
        }
        if (file->type == FS_TYPE_EPOLL) {
                epoll_fs_file_destroy(file);
                return;
        }
        if (file->type == FS_TYPE_EVENTFD) {
                eventfd_fs_file_destroy(file);
                return;
        }
        if (file->type == FS_TYPE_SIGNALFD) {
                signalfd_fs_file_destroy(file);
                return;
        }
        if (file->type == FS_TYPE_INOTIFY) {
                inotify_fs_file_destroy(file);
                return;
        }
        if (file->type == FS_TYPE_TIMERFD) {
                timerfd_fs_file_destroy(file);
                return;
        }
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops) continue;
                if (fs_file_matches_driver(drv, file)) {
                        if (drv->ops->release) drv->ops->release(file);
                        return;
                }
        }

        {
                static int fallback_trace_left = 20;
                if (!heap_ptr_is_kmalloc(file) && fallback_trace_left-- > 0) {
                        thread_t *t = thread_current();
                        klogprintf("filefree-fallback: f=%p path=%p type=%d caller=%p tid=%llu name=%s\n",
                                   (void *)file, (void *)file->path, file->type,
                                   __builtin_return_address(0),
                                   (unsigned long long)(t ? t->tid : 0),
                                   t && t->name[0] ? t->name : "-");
                }
        }
        kfree((void*)file->path);
        kfree(file);
}

int fs_file_set_user_path(struct fs_file *file, const char *user_path) {
        if (!file || !user_path || !user_path[0])
                return -1;
        size_t plen = strlen(user_path) + 1;
        char *pp = (char *)kmalloc(plen);
        if (!pp)
                return -1;
        memcpy(pp, user_path, plen);
        if (file->path)
                kfree((void *)file->path);
        file->path = pp;
        return 0;
}

int fs_chmod(const char *path, mode_t mode) {
        if (!path) return -1;
        if (fs_private_source_denied(path)) return -1;
        char normalized[512];
        if (fs_resolve_parent_path(path, normalized, sizeof(normalized)) != 0)
                return -1;
        path = normalized;
        if (fs_mount_is_readonly(path)) return -30;
        char backing[512];
        if (fs_translate_mount_path(path, backing, sizeof(backing)) != 0) return -1;
        path = backing;
        struct fs_driver *mount_drv = fs_match_mount(path);
        if (mount_drv && mount_drv->ops && mount_drv->ops->chmod) {
                int r = mount_drv->ops->chmod(path, mode);
                if (r == 0) return 0;
        }
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops || !drv->ops->chmod) continue;
                int r = drv->ops->chmod(path, mode);
                if (r == 0) return 0;
                if (r < 0 && r != -1) return -1;
        }
        return -1;
}

int fs_link(const char *oldpath, const char *newpath) {
        if (!oldpath || !newpath) return -1;
        if (fs_private_source_denied(oldpath) || fs_private_source_denied(newpath)) return -1;
        char old_normalized[512], new_normalized[512];
        if (fs_resolve_parent_path(oldpath, old_normalized, sizeof(old_normalized)) != 0 ||
            fs_resolve_parent_path(newpath, new_normalized, sizeof(new_normalized)) != 0)
                return -1;
        oldpath = old_normalized;
        newpath = new_normalized;
        if (fs_mount_is_readonly(newpath)) return -30;
        if (fs_get_mount_index(oldpath) != fs_get_mount_index(newpath))
                return -18; /* EXDEV */
        char old_backing[512], new_backing[512];
        if (fs_translate_mount_path(oldpath, old_backing, sizeof(old_backing)) != 0 ||
            fs_translate_mount_path(newpath, new_backing, sizeof(new_backing)) != 0)
                return -1;
        oldpath = old_backing;
        newpath = new_backing;
        struct fs_driver *mount_drv = fs_match_mount(oldpath);
        if (mount_drv && mount_drv->ops && mount_drv->ops->link) {
                int r = mount_drv->ops->link(oldpath, newpath);
                if (r == 0) return 0;
                if (r < 0) return r;
        }
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops || !drv->ops->link) continue;
                int r = drv->ops->link(oldpath, newpath);
                if (r == 0) return 0;
                if (r < 0 && r != -1) return r;
        }
        return -1;
}

int fs_rename(const char *oldpath, const char *newpath) {
        if (!oldpath || !newpath) return -1;
        if (fs_private_source_denied(oldpath) || fs_private_source_denied(newpath)) return -1;
        char old_normalized[512], new_normalized[512];
        if (fs_resolve_parent_path(oldpath, old_normalized, sizeof(old_normalized)) != 0 ||
            fs_resolve_parent_path(newpath, new_normalized, sizeof(new_normalized)) != 0)
                return -1;
        oldpath = old_normalized;
        newpath = new_normalized;
        if (fs_mount_is_readonly(oldpath) || fs_mount_is_readonly(newpath)) return -30;
        char old_backing[512], new_backing[512];
        if (fs_translate_mount_path(oldpath, old_backing, sizeof(old_backing)) != 0 ||
            fs_translate_mount_path(newpath, new_backing, sizeof(new_backing)) != 0)
                return -1;
        oldpath = old_backing;
        newpath = new_backing;
        if (strcmp(oldpath, newpath) == 0) return 0;
        struct stat moved_stat;
        int is_dir = vfs_lstat(old_normalized, &moved_stat) == 0 &&
                     (moved_stat.st_mode & 0170000u) == S_IFDIR;
        struct fs_driver *mount_drv = fs_match_mount(oldpath);
        if (mount_drv && mount_drv->ops && mount_drv->ops->rename) {
                int r = mount_drv->ops->rename(oldpath, newpath);
                if (r == 0) {
                        inotify_notify_move(old_normalized, new_normalized, is_dir);
                        return 0;
                }
                if (r < 0) return r;
        }
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops || !drv->ops->rename) continue;
                int r = drv->ops->rename(oldpath, newpath);
                if (r == 0) {
                        inotify_notify_move(old_normalized, new_normalized, is_dir);
                        return 0;
                }
                if (r < 0 && r != -1) return r;
        }
        return -1;
}

int fs_unlink(const char *path) {
        if (!path) return -1;
        if (fs_private_source_denied(path)) return -1;
        char normalized[512];
        if (fs_resolve_parent_path(path, normalized, sizeof(normalized)) != 0)
                return -1;
        path = normalized;
        if (fs_mount_is_readonly(path)) return -30;
        char backing[512];
        if (fs_translate_mount_path(path, backing, sizeof(backing)) != 0) return -1;
        path = backing;
        struct stat removed_stat;
        int is_dir = vfs_lstat(normalized, &removed_stat) == 0 &&
                     (removed_stat.st_mode & 0170000u) == S_IFDIR;
        struct fs_driver *mount_drv = fs_match_mount(path);
        if (mount_drv && mount_drv->ops && mount_drv->ops->unlink) {
                int r = mount_drv->ops->unlink(path);
                if (r == 0) {
                        inotify_notify_entry(normalized, 0x00000200u | (is_dir ? 0x40000000u : 0), 0);
                        return 0;
                }
                if (r < 0) return r;
        }
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv || !drv->ops || !drv->ops->unlink) continue;
                int r = drv->ops->unlink(path);
                if (r == 0) {
                        inotify_notify_entry(normalized, 0x00000200u | (is_dir ? 0x40000000u : 0), 0);
                        return 0;
                }
                if (r < 0 && r != -1) return r;
        }
        return -1;
}

ssize_t fs_readdir_next(struct fs_file *file, void *buf, size_t size) {
        if (!file) return -1;
        ssize_t r = fs_read(file, buf, size, file->pos);
        if (r <= 0) return r;

        /* Directory reads must advance by whole dirent records, otherwise the next
           call can start in the middle of an entry and userspace `getdents*` parsing
           will fail (this is what makes mountpoints like /dev appear "missing"). */
        size_t rr = (size_t)r;
        size_t off = 0;
        while (off + sizeof(struct ext2_dir_entry) <= rr) {
                struct ext2_dir_entry *de = (struct ext2_dir_entry*)((uint8_t*)buf + off);
                if (de->rec_len < (uint16_t)sizeof(struct ext2_dir_entry)) break;
                size_t rec = (size_t)de->rec_len;
                if (rec == 0) break;
                if (off + rec > rr) break; /* partial record at end */
                off += rec;
        }
        if (off == 0) {
                /* Fallback: avoid stalling on unexpected formats. */
                file->pos += (off_t)rr;
                return r;
        }
        file->pos += (off_t)off;
        return (ssize_t)off;
}

int vfs_fstat(struct fs_file *file, struct stat *st) {
        if (!file || !st) return -1;
        memset(st, 0, sizeof(*st));
        /* try driver-specific if possible */
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv) continue;
                if (!fs_file_matches_driver(drv, file)) continue;
                const char *name = drv->ops ? drv->ops->name : NULL;
                if (name && strcmp(name, "sysfs") == 0) {
                        if (sysfs_fill_stat(file, st) == 0) goto fix_mode;
                } else if (name && (strcmp(name, "ramfs") == 0 || strcmp(name, "tmpfs") == 0)) {
                        if (ramfs_fill_stat(file, st) == 0) goto fix_mode;
                } else if (name && strcmp(name, "procfs") == 0) {
                        if (procfs_fill_stat(file, st) == 0) goto fix_mode;
                } else if (name && strcmp(name, "devfs") == 0) {
                        if (devfs_fill_stat(file, st) == 0) goto fix_mode;
                } else if (name && strcmp(name, "squashfs") == 0) {
                        if (squashfs_fill_stat(file, st) == 0) goto fix_mode;
                } else if (name && (strcmp(name, "overlay") == 0 || strcmp(name, "overlayfs") == 0)) {
                        if (overlayfs_fill_stat(file, st) == 0) goto fix_mode;
                } else if (name && strcmp(name, "fat32") == 0) {
                        if (fat32_fill_stat(file, st) == 0) goto fix_mode;
                } else if (name && strcmp(name, "minix") == 0) {
                        if (minix_fill_stat(file, st) == 0) goto fix_mode;
                } else if (name && (strcmp(name, "ext2") == 0 || strcmp(name, "ext3") == 0)) {
                        if (ext2_fill_stat(file, st) == 0) goto fix_mode;
                } else if (name && (strcmp(name, "iso9660") == 0 || strcmp(name, "isofs") == 0)) {
                        if (isofs_fill_stat(file, st) == 0) goto fix_mode;
                }
                break;
        }
        /* fallback: fill from fs_file fields */
        if (file->type == FS_TYPE_DIR)
                st->st_mode = S_IFDIR | 0755;
        else if (file->type == FS_TYPE_PIPE)
                st->st_mode = S_IFIFO | 0600;
        else if (file->type == FS_TYPE_SOCKET)
                st->st_mode = S_IFSOCK | 0666;
        else
                st->st_mode = S_IFREG | 0644;

        goto done;
fix_mode:
        /* Add type bits only when driver left them zero. Do not overwrite existing type
           so boot init path is not changed (avoids rc=-1 when exec fails for script/interp). */
        {
                unsigned int have_type = (st->st_mode & 0170000u);
                if (have_type == 0) {
                        unsigned int want_type = S_IFREG;
                        if (file->type == FS_TYPE_DIR) want_type = S_IFDIR;
                        else if (file->type == FS_TYPE_PIPE) want_type = S_IFIFO;
                        else if (file->type == FS_TYPE_SOCKET) want_type = S_IFSOCK;
                        st->st_mode = (st->st_mode & 07777u) | want_type;
                }
        }
        /* Linux: each mount is a distinct st_dev so tools can detect mountpoints
         * (stat(path).st_dev != stat(path/..).st_dev). */
        {
                uint64_t device = __atomic_load_n(&file->mount_device, __ATOMIC_ACQUIRE);
                if (!device && file->path) device = fs_get_mount_device(file->path);
                st->st_dev = (dev_t)(device ? device : 1);
        }
        return 0;
done:
        st->st_size = (off_t)file->size;
        st->st_nlink = 1;
        {
                uint64_t device = __atomic_load_n(&file->mount_device, __ATOMIC_ACQUIRE);
                if (!device && file->path) device = fs_get_mount_device(file->path);
                st->st_dev = (dev_t)(device ? device : 1);
        }
        return 0;
}

int vfs_ftruncate(struct fs_file *file, off_t length) {
        if (!file) return -9; /* EBADF */
        if (!file->is_memfd && file->path && fs_mount_is_readonly(file->path)) return -30; /* EROFS */
        for (int i = 0; i < g_drivers_count; i++) {
                struct fs_driver *drv = g_drivers[i];
                if (!drv) continue;
                if (!fs_file_matches_driver(drv, file)) continue;
                const char *name = drv->ops ? drv->ops->name : NULL;
                if (name && (strcmp(name, "ramfs") == 0 || strcmp(name, "tmpfs") == 0))
                        return ramfs_ftruncate(file, length);
                if (name && strcmp(name, "fat32") == 0)
                        return fat32_ftruncate(file, length);
                if (name && strcmp(name, "ext2") == 0)
                        return ext2_ftruncate(file, length);
                if (name && (strcmp(name, "overlay") == 0 || strcmp(name, "overlayfs") == 0))
                        return overlayfs_ftruncate(file, length);
                /* Matched a driver without truncate — try others (e.g. wrap vs inner). */
                continue;
        }
        return -95; /* EOPNOTSUPP */
}

int vfs_stat(const char *path, struct stat *st) {
        thread_t *caller = thread_current();
        if (caller) caller->fs_open_error = 0;
        if (!path || !st) return -1;
        int ns_pid;
        enum ns_type ns_type;
        if (ns_parse_proc_ns_path(path, &ns_pid, &ns_type) == 0) {
                process_t *process = process_find((uint64_t)(unsigned)ns_pid);
                if (!process) return -1;
                memset(st, 0, sizeof(*st));
                st->st_dev = 0x6e736673u; /* nsfs */
                st->st_ino = ns_inum(process, ns_type);
                st->st_mode = S_IFREG | 0444;
                st->st_nlink = 1;
                return 0;
        }
        struct fs_file *f = fs_open(path);
        if (!f) return -1;
        int r = vfs_fstat(f, st);
        fs_file_free(f);
        return r;
}

/* Like lstat(): do not follow the final symlink. */
int vfs_lstat(const char *path, struct stat *st) {
        thread_t *caller = thread_current();
        if (caller) caller->fs_open_error = 0;
        if (!path || !st) return -1;
        int ns_pid;
        enum ns_type ns_type;
        if (ns_parse_proc_ns_path(path, &ns_pid, &ns_type) == 0)
                return vfs_stat(path, st);
        char normalized[512];
        if (fs_resolve_parent_path(path, normalized, sizeof(normalized)) != 0)
                return -1;
        path = normalized;
        struct fs_file *f = fs_open_nofollow(path);
        if (!f) return -1;
        int r = vfs_fstat(f, st);
        fs_file_free(f);
        return r;
}

/* Read symlink target into buf. Returns bytes copied (no NUL) or -1 on error. */
ssize_t vfs_readlink(const char *path, char *buf, size_t bufsiz) {
        if (!path || !buf || bufsiz == 0) return -1;
        char ns_target[64];
        int ns_len = ns_readlink_proc(path, ns_target, sizeof(ns_target));
        if (ns_len >= 0) {
                size_t copy = (size_t)ns_len < bufsiz ? (size_t)ns_len : bufsiz;
                memcpy(buf, ns_target, copy);
                return (ssize_t)copy;
        }
        char normalized[512];
        if (fs_resolve_parent_path(path, normalized, sizeof(normalized)) != 0)
                return -1;
        path = normalized;
        struct fs_file *f = fs_open_nofollow(path);
        if (!f) return -1;
        struct stat st;
        if (vfs_fstat(f, &st) != 0 || ((st.st_mode & S_IFLNK) != S_IFLNK)) {
                fs_file_free(f);
                return -1;
        }
        size_t sz = (size_t)f->size;
        if (sz > bufsiz) sz = bufsiz;
        ssize_t rr = fs_read(f, buf, sz, 0);
        fs_file_free(f);
        return rr;
}
