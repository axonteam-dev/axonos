#ifndef AXON_AUTOFS_WAIT_H
#define AXON_AUTOFS_WAIT_H

#include <autofs_mount.h>
#include <spinlock.h>

#define AXON_AUTOFS_WAITERS 64

struct axon_autofs_waiter {
  uint32_t token; /* zero denotes a pipe-space waiter */
  int tid;
};

/* One instance per mount. Remains alive until mount_destroy succeeds. */
struct axon_autofs_wait {
  spinlock_t lock;
  unsigned long irqflags;
  int canceled;
  struct axon_autofs_waiter waiters[AXON_AUTOFS_WAITERS];
};

void axon_autofs_wait_init(struct axon_autofs_wait *);
const struct axon_autofs_mount_ops *axon_autofs_wait_ops(void);

#endif
