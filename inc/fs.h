#ifndef INC_FS_H
#define INC_FS_H

#include <stdint.h>
#include <stddef.h>
#include <stat.h>

/* ssize_t may not be available in this kernel environment */
typedef long ssize_t;

/* Generic filesystem file handle returned to callers */
struct fs_file {
    const char *path;          /* logical path */
    void *fs_private;         /* pointer managed by filesystem implementation */
    void *driver_private;     /* optional per-file driver data */
    size_t size;
    off_t pos;
    int type;                 /* FS_TYPE_* (set by driver) */
    int refcount;             /* VFS reference count for this handle */
    int fd_refcount;          /* installed descriptors; excludes VMAs/kernel refs */
    /* Linux open(2) flags. O_NONBLOCK is 0x800 on x86_64; apt fcntl()s this
     * on method pipes and then treats EAGAIN as "wait for select". */
    int flags;
    /* Stable page-cache key. 0 means this handle is not cacheable. */
    uint64_t backing_id;
    uint64_t backing_gen;
    uint64_t mount_device;     /* st_dev captured at open, survives overmount */
    int limit_accounted;      /* counted once per open file description */
    uint8_t inode_kind_known; /* driver already supplied the no-follow inode type */
    uint8_t is_symlink;       /* unresolved symlink; fs_open must resolve it */
    uint8_t is_memfd;         /* anonymous memfd; seals are initially locked */
};

/* Filesystem driver operations (minimal set) */
struct fs_driver_ops {
    const char *name; /* short name of FS (e.g., "ext2") */

    /* Try to create a file at path. Return 0 on success, negative on error.
       If success, allocate and return fs_file via out_file (caller frees with fs_file_free).
       Drivers may choose to accept or reject paths (return -1 to indicate not-handled). */
    int (*create)(const char *path, struct fs_file **out_file);
    /* Make directory (create directory entry). Return 0 on success. Optional. */
    int (*mkdir)(const char *path);

    /* Open existing file. Return 0 on success and set out_file. Return -1 if driver does not handle path.
       Return negative errno-like on other errors. */
    int (*open)(const char *path, struct fs_file **out_file);

    /* Read from file; return number of bytes read or negative error */
    ssize_t (*read)(struct fs_file *file, void *buf, size_t size, size_t offset);

    /* Write to file; return bytes written or negative error */
    ssize_t (*write)(struct fs_file *file, const void *buf, size_t size, size_t offset);

    /* Optional cleanup for fs_file allocated by driver */
    void (*release)(struct fs_file *file);
    /* Optional: report the file's current page-cache generation.  Handles for
     * mutable inodes (ramfs/tmpfs) may have captured a stale backing_gen at
     * open(); pagecache_get() consults this so a generation bump (write(2),
     * ftruncate, unlink) never makes live MAP_SHARED frames unreachable. */
    uint64_t (*current_generation)(struct fs_file *file);
    /* Optional chmod operation: set mode for path */
    int (*chmod)(const char *path, mode_t mode);
    /* Optional hard link: link(oldpath, newpath). Return 0 on success. */
    int (*link)(const char *oldpath, const char *newpath);
    /* Optional rename: rename(oldpath, newpath). Return 0 on success. */
    int (*rename)(const char *oldpath, const char *newpath);
    /* Optional unlink/remove: unlink(path). Return 0 on success. */
    int (*unlink)(const char *path);
    /* open() returns Linux -errno rather than legacy driver-specific errors. */
    int open_returns_errno;
    /* A completed automount may request a fresh mount-table walk with -EAGAIN. */
    int open_rewalk_eagain;
    /* Synchronize this handle; return 0 or a negative errno. */
    int (*sync)(struct fs_file *file);
};

/* Registered driver object */
struct fs_driver {
    struct fs_driver_ops *ops;
    void *driver_data; /* for future use */
};
struct fs_mount_ref;

/* extendable driver operations (chmod optional) */
/* Note: keep single definition above; chmod added here for drivers that support it */

/* Public VFS API */
/* Directory-entry notifications for inotify consumers. */
void inotify_notify_entry(const char *path, uint32_t mask, uint32_t cookie);
void inotify_notify_move(const char *oldpath, const char *newpath, int is_dir);
int fs_register_driver(struct fs_driver *drv);
int fs_unregister_driver(struct fs_driver *drv);
int fs_mount(const char *path, struct fs_driver *drv);
/* The table takes its own reference; caller retains its reference. drv and
 * drv->ops must have static/kernel lifetime: legacy driver lookups return raw
 * driver pointers. Per-mount mutable state belongs only in the retained ref. */
int fs_mount_with_ref(const char *path, struct fs_driver *drv, struct fs_mount_ref *ref);
/* Returns a retained ref for the visible longest-prefix mount, or NULL.
 * If requested, device is captured under the same namespace lock. */
struct fs_mount_ref *fs_get_mount_ref(const char *path, uint64_t *device);
/* Find an exact managed layer even underneath an overmount; returns a ref. */
struct fs_mount_ref *fs_get_mount_ref_by_device(const char *path, uint64_t device);
/* Bind an existing regular file at another existing regular-file path. */
int fs_bind_mount_file(const char *source, const char *target);
int fs_bind_mount_dir(const char *source, const char *target, uint64_t flags);
int fs_mount_move(const char *source, const char *target);
int fs_mount_private_tmpfs(const char *target, uint32_t mnt_ns, uint32_t serial,
                           mode_t mode);
int fs_path_is_private_mount_backing(const char *path);
/* Unmount previously mounted path. Returns 0 on success, -1 on error */
int fs_unmount(const char *path);
/* Return driver mounted for path (NULL if none) — longest prefix match. */
struct fs_driver *fs_get_mount_driver(const char *path);
/* Return the registered driver owning an open file handle. */
struct fs_driver *fs_get_file_driver(const struct fs_file *file);
/* Fail closed if the backing filesystem has no synchronization operation. */
int fs_sync_file(struct fs_file *file);
/* Exact mountpoint only (Linux: path is a mount point, not merely under one). */
struct fs_driver *fs_get_mount_driver_exact(const char *path);
/* Mount table index for longest-prefix match, or -1. Used for st_dev. */
int fs_get_mount_index(const char *path);
uint64_t fs_get_mount_device(const char *path);
/* Get mount path for a registered driver. Returns 0 on success and fills out, -1 if not found. */
int fs_get_mount_path(const struct fs_driver *drv, char *out, size_t outlen);
/* Get the matching mount prefix for a given path (longest prefix). Returns 0 on success. */
int fs_get_matching_mount_prefix(const char *path, char *out, size_t outlen);
/* Get basenames of mount points that are direct children of dir_path. Fills names[][64], returns count. */
int fs_get_mount_children(const char *dir_path, char names[][64], int max_count);
/* Enumerate mounted filesystems. Returns current mount count. */
int fs_mount_count(void);
/* Get mount entry by index: path and fs short name (ops->name). Returns 0 on success. */
int fs_mount_get(int index, char *out_path, size_t out_path_len, char *out_fs_name, size_t out_fs_name_len);
/* Get the mount source shown in /proc/mounts (device path for block mounts). */
int fs_mount_get_source(int index, char *out_source, size_t out_source_len);
/* Set the source after mounting a block-backed filesystem. */
int fs_mount_set_source(const char *path, const char *source);
uint64_t fs_mount_flags(const char *path);
int fs_mount_is_readonly(const char *path);
int fs_mount_set_flags(const char *path, uint64_t flags);
int fs_mount_update_flags(const char *path, uint64_t set, uint64_t clear,
                          int recursive);

/* High-level helpers which dispatch to registered drivers in registration order */
struct fs_file *fs_create_file(const char *path);
struct fs_file *fs_open(const char *path);
/* Like fs_open(), but do not follow a final symlink (lstat/lgetxattr semantics). */
struct fs_file *fs_open_nofollow(const char *path);
/* Resolve symlinks in parent components only, preserving the final dentry. */
int fs_resolve_parent_path(const char *path, char *out, size_t out_cap);
int fs_resolve_symlink_path(const char *path, char *out, size_t out_cap);
ssize_t fs_read(struct fs_file *file, void *buf, size_t size, size_t offset);
ssize_t fs_write(struct fs_file *file, const void *buf, size_t size, size_t offset);
uint64_t fs_file_max_get(void);
int fs_file_max_set(uint64_t value);
uint32_t fs_nr_open_get(void);
int fs_nr_open_set(uint64_t value);
int fs_file_account(struct fs_file *file);
int fs_file_open_error_get(void);
/* Live page-cache generation for a handle; defaults to backing_gen. */
uint64_t fs_current_generation(struct fs_file *file);
void fs_file_free(struct fs_file *file);
/* Bump refcount (mmap VMA / dup). Pair with fs_file_free. */
void fs_file_get(struct fs_file *file);
/* Track descriptor-table references separately from general VFS references. */
void fs_file_fd_open(struct fs_file *file);
int fs_file_fd_close(struct fs_file *file);
int fs_file_fd_count(const struct fs_file *file);
/* Retain user-facing path spelling on an open handle (openat). */
int fs_file_set_user_path(struct fs_file *file, const char *user_path);
/* Read next chunk from directory/file using and advancing file->pos */
ssize_t fs_readdir_next(struct fs_file *file, void *buf, size_t size);

/* POSIX-like stat helpers */
int vfs_fstat(struct fs_file *file, struct stat *st);
/* Truncate/grow open file where driver supports it. Returns 0 or negative -errno (Linux). */
int vfs_ftruncate(struct fs_file *file, off_t length);
/* Pseudo filesystems (procfs/sysfs/devfs) expose attribute files without an
 * inode truncate operation. Linux still accepts open(O_TRUNC) on them and
 * ignores the truncation, which is what "echo 1 > /proc/..." relies on. */
int fs_open_truncate_is_noop(const struct fs_file *file);
int vfs_stat(const char *path, struct stat *st);
int vfs_lstat(const char *path, struct stat *st);
ssize_t vfs_readlink(const char *path, char *buf, size_t bufsiz);
int fs_chmod(const char *path, mode_t mode);
int fs_link(const char *oldpath, const char *newpath);
int fs_rename(const char *oldpath, const char *newpath);
int fs_mkdir(const char *path);
/* Unlink/remove a file. Returns 0 on success. */
int fs_unlink(const char *path);

/* file types */
#define FS_TYPE_UNKNOWN 0
#define FS_TYPE_REG     1
#define FS_TYPE_DIR     2
#define FS_TYPE_PIPE    3
/* Syscall-layer inet/unix socket (see SYSCALL_FTYPE_SOCKET in syscall.c). */
#define FS_TYPE_SOCKET  0x534F434Bu
/* epoll file descriptor (SYSCALL_FTYPE_EPOLL). */
#define FS_TYPE_EPOLL   0x45504F4Cu
/* Linux eventfd(2) counter fd. */
#define FS_TYPE_EVENTFD 0x45464446u /* 'EFDF' */
#define FS_TYPE_SIGNALFD 0x53464446u /* 'SFDF' */
#define FS_TYPE_INOTIFY  0x494E4F54u /* 'INOT' */
#define FS_TYPE_TIMERFD  0x54494D46u /* 'TIMF' */

/* Called by fs_file_free on final unref; tears down TCP/unix private state. */
void net_fs_file_destroy(struct fs_file *f);
/* Called by fs_file_free on final unref of an epoll fd. */
void epoll_fs_file_destroy(struct fs_file *f);
/* Called by fs_file_free on final unref of an eventfd. */
void eventfd_fs_file_destroy(struct fs_file *f);
void signalfd_fs_file_destroy(struct fs_file *f);
void inotify_fs_file_destroy(struct fs_file *f);
void timerfd_fs_file_destroy(struct fs_file *f);
/* Full-file OFD locks (fcntl F_OFD_*); keyed by inode, owned by open file
 * description, automatically released on final fs_file_free(). */
int fs_ofd_lock_try(struct fs_file *file, short type, short *conflict, int query);
/* Linux: remove epoll watches after the last descriptor for a file closes. */
void epoll_notify_file_closed(struct fs_file *file);

/* Called by thread_fd_close when closing a pipe end; f->type == FS_TYPE_PIPE. */
void pipe_release_end(struct fs_file *f);

/* Pipe end markers in fs_file.fs_private. Avoid NULL/1 — those collide with VFS. */
#define PIPE_END_READ  ((void *)(uintptr_t)0x50595045u) /* 'PIPE' */
#define PIPE_END_WRITE ((void *)(uintptr_t)0x50595057u) /* 'PIPW' */
static inline int fs_pipe_is_write_end(const struct fs_file *f) {
    if (!f) return 0;
    return f->fs_private == PIPE_END_WRITE || f->fs_private == (void *)1;
}
static inline int fs_pipe_is_read_end(const struct fs_file *f) {
    if (!f) return 0;
    return f->fs_private == PIPE_END_READ || f->fs_private == NULL;
}

#endif /* INC_FS_H */
