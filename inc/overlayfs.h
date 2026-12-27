/* Minimal overlayfs: upper=ramfs, lower=squashfs (Linux live-root style). */
#pragma once

#include <fs.h>
#include <stat.h>

#ifdef __cplusplus
extern "C" {
#endif

int overlayfs_register(void);
int overlayfs_unregister(void);

/* Replace the VFS mount at "/" with overlay (upper=ramfs, lower=prepared squashfs).
 * Requires squashfs_prepare_image() and an existing ramfs tree. */
int overlayfs_mount_root(void);

/* Linux overlay upperdir= — path of an already-mounted FS used as upper.
 * Empty/NULL restores ramfs (live default). */
int overlayfs_set_upperdir(const char *path);

struct fs_driver *overlayfs_get_driver(void);
int overlayfs_has_builtin_upper(void);
int overlayfs_fill_stat(struct fs_file *file, struct stat *st);
int overlayfs_ftruncate(struct fs_file *file, off_t length);
int overlayfs_symlink(const char *path, const char *target);
/* Link an open (anonymous, e.g. O_TMPFILE) overlay file into newpath by
 * linking its inner upper inode. Returns 0 / -errno-ish (ramfs semantics). */
int overlayfs_link_open_file(struct fs_file *file, const char *newpath);
int overlayfs_chown(const char *path, uid_t uid, gid_t gid);
int overlayfs_lchown(const char *path, uid_t uid, gid_t gid);
ssize_t overlayfs_getxattr(const char *path, const char *name, void *value, size_t size);
ssize_t overlayfs_listxattr(const char *path, char *list, size_t size);
int overlayfs_setxattr(const char *path, const char *name, const void *value, size_t size, int flags);
int overlayfs_removexattr(const char *path, const char *name);

#ifdef __cplusplus
}
#endif
