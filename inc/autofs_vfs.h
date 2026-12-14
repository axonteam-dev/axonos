#ifndef AXON_AUTOFS_VFS_H
#define AXON_AUTOFS_VFS_H

#include <autofs_mount.h>

int axon_autofs_vfs_register(void);
int axon_autofs_vfs_is_registered(void);
/* Registers the built-in direct-v5 engine and its actual control device. */
int axon_autofs_register(void);
void axon_autofs_publish_sysfs(void);
int axon_autofs_vfs_mount(const char *path,
                          const struct axon_autofs_mount_options *,
                          struct fs_file *retained_pipe);
/* Returns a new, retained file for an exact autofs layer, including one
 * beneath a covering mount. The caller must install it or fs_file_free it. */
struct fs_file *axon_autofs_vfs_control_file(const char *path, uint32_t device,
                                              int *error);
/* The caller must hold a live file reference for the whole runtime operation. */
struct axon_autofs_mount *axon_autofs_vfs_file_runtime(struct fs_file *);

#endif
