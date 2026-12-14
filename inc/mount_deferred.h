#ifndef AXON_MOUNT_DEFERRED_H
#define AXON_MOUNT_DEFERRED_H

/* One-shot, embedded item. The callback runs in a kernel worker without the
 * namespace lock and may release VFS objects and free the containing object.
 * Initialize before publishing the mount; never enqueue the same item twice.
 * A filesystem must successfully start the worker before publishing any
 * mount whose final reference enqueues an item. */
struct mount_deferred {
    struct mount_deferred *next;
    void (*run)(struct mount_deferred *);
    int queued;
};

void mount_deferred_init(struct mount_deferred *,
                         void (*run)(struct mount_deferred *));
int mount_deferred_start(void);
/* IRQ-safe, allocation-free, including under the namespace lock. */
int mount_deferred_enqueue(struct mount_deferred *);
/* Process a detached batch; safe only in sleepable thread context. */
void mount_deferred_drain(void);

#endif
