#ifndef AXON_AUTOFS_INSTANCE_H
#define AXON_AUTOFS_INSTANCE_H

#include <autofs_mount.h>
#include <mount_ref.h>

struct axon_autofs_instance;

/* pipe must already be a safely retained live descriptor. Returns NULL and a
 * negative errno on failure. The caller owns the initial mount reference.
 * Before dropping it, either publish it with fs_mount_with_ref() or call
 * abandon() if publication failed. */
struct axon_autofs_instance *
axon_autofs_instance_create(const struct axon_autofs_mount_options *,
                            struct fs_file *pipe, int *error);
struct fs_mount_ref *axon_autofs_instance_ref(struct axon_autofs_instance *);
/* Caller must hold ref for the entire use of the returned runtime. */
struct axon_autofs_mount *axon_autofs_instance_runtime(struct fs_mount_ref *);
/* Only for an instance never successfully published in a mount table. */
void axon_autofs_instance_abandon(struct axon_autofs_instance *);

#endif
