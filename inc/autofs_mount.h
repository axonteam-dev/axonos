#ifndef AXON_AUTOFS_MOUNT_H
#define AXON_AUTOFS_MOUNT_H

#include <autofs.h>
#include <autofs_options.h>
#include <autofs_ioctl.h>
#include <fs.h>

/* Runtime integration boundary, not a registered VFS filesystem.
   All callbacks use ctx. lock protects the core and runtime state. wait_token
   is called with that lock held and must atomically enqueue and release it,
   then reacquire it before returning; spurious wakeups are permitted.
   wake runs under the lock and must wake all waiters for the token.

   wait_pipe must wait for write space without a lost wakeup after an EAGAIN
   and return 0 to retry, or a negative errno. It runs unlocked. shutdown_wake
   runs under the lock and must also interrupt every wait_pipe, including one
   racing with shutdown or catatonic. It must leave a persistent cancellation
   indication so a waiter entering after the wake cannot miss it.
   These callbacks must not reenter this runtime while holding its lock. */
struct axon_autofs_mount_ops
{
  void (*lock) (void *);
  void (*unlock) (void *);
  void (*wake) (void *, uint32_t);
  int (*wait_token) (void *, uint32_t);
  int (*wait_pipe) (void *, struct fs_file *);
  void (*shutdown_wake) (void *);
};

struct axon_autofs_mount
{
  struct axon_autofs core;
  struct axon_autofs_mount_options options;
  struct axon_autofs_mount_ops ops;
  void *context;
  struct fs_file *pipe;
  unsigned int active;
  uint64_t timeout_seconds; /* expiry policy; not a kernel timer */
  int shutting_down;
};

/* pipe must already be a LIVE, safely acquired reference to the fd specified
   in options. This function takes its own reference; caller retains its own.
   Caller must serialize initialization and must keep mount, slots and callback
   context alive until shutdown and successful destroy. A raw unsynchronized
   fd-table lookup is not a safe reference. */
int axon_autofs_mount_init (struct axon_autofs_mount *,
                            struct axon_autofs_slot *, size_t,
                            const struct axon_autofs_mount_options *,
                            struct fs_file *,
                            const struct axon_autofs_mount_ops *, void *);

/* A direct-root lookup: returns 1 for daemon-pgrp bypass, 0 only on READY,
   otherwise a negative errno. READY is not proof of a mounted filesystem:
   VFS must rewalk and verify the mount after 0. Caller supplies trusted
   credentials and metadata. */
int axon_autofs_mount_lookup (struct axon_autofs_mount *, uint32_t, uint32_t,
                              uint64_t, uint32_t, uint32_t, uint32_t,
                              uint32_t);
/* Only daemon pgrp or a caller already checked as privileged may control. */
int axon_autofs_mount_reply (struct axon_autofs_mount *, uint32_t, int,
                             uint32_t, int);
int axon_autofs_mount_catatonic (struct axon_autofs_mount *, uint32_t, int);
/* Dispatch on an externally retained mount after ioctl buffer validation.
   The caller must also have checked CAP_SYS_ADMIN. */
int axon_autofs_mount_ioctl (struct axon_autofs_mount *, unsigned int,
                             struct axon_autofs_dev_ioctl *, uint32_t);

/* Shutdown is permanent, wakes requests and prevents new operations. Shutdown
   calls must have returned before destroy is attempted. Destroy
   returns -EBUSY while operations remain. Caller must prevent any concurrent
   or subsequent API entry when calling destroy, including blocked entrants;
   mount-table lookup and object lifetime must be synchronized externally. */
void axon_autofs_mount_shutdown (struct axon_autofs_mount *);
int axon_autofs_mount_destroy (struct axon_autofs_mount *);

#endif
