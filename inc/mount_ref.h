#ifndef AXON_MOUNT_REF_H
#define AXON_MOUNT_REF_H

#include <stdint.h>

/* Embedded in a filesystem-owned object. The initial reference belongs to
 * its creator. Each mount table entry, open handle, and lookup must hold one.
 * release may run with IRQs disabled and the namespace lock held; it must not
 * sleep, acquire the namespace lock, or call into VFS. */
struct fs_mount_ref {
    uint32_t refs;
    void (*release)(struct fs_mount_ref *);
    /* The namespace lock serializes mounts and detached. */
    uint32_t mounts;
    int detached;
    void (*last_unmount)(struct fs_mount_ref *);
};

static inline void fs_mount_ref_init(struct fs_mount_ref *ref,
                                     void (*release)(struct fs_mount_ref *)) {
    ref->refs = 1;
    ref->release = release;
    ref->mounts = 0;
    ref->detached = 0;
    ref->last_unmount = 0;
}

/* Set only before publication. Callback runs under namespace lock and must
 * be IRQ-safe and nonblocking. It may retain ref and queue deferred work. */
static inline void fs_mount_ref_set_last_unmount(struct fs_mount_ref *ref,
                                                 void (*callback)(struct fs_mount_ref *)) {
    ref->last_unmount = callback;
}

/* Caller must already own a reference, or hold the table lock protecting one. */
static inline int fs_mount_ref_get(struct fs_mount_ref *ref) {
    if (!ref) return 0;
    uint32_t refs = __atomic_load_n(&ref->refs, __ATOMIC_RELAXED);
    do {
        if (!refs || refs == UINT32_MAX) return -1;
    } while (!__atomic_compare_exchange_n(&ref->refs, &refs, refs + 1, 1,
                                           __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return 0;
}

static inline void fs_mount_ref_put(struct fs_mount_ref *ref) {
    if (ref && __atomic_sub_fetch(&ref->refs, 1, __ATOMIC_ACQ_REL) == 0)
        ref->release(ref);
}

/* Both operations require the namespace table lock. attach takes the table
 * reference. detach calls last_unmount once, before the caller drops it. */
static inline int fs_mount_ref_attach(struct fs_mount_ref *ref) {
    if (!ref) return 0;
    if (ref->detached || ref->mounts == UINT32_MAX ||
        fs_mount_ref_get(ref) != 0) return -1;
    ref->mounts++;
    return 0;
}

static inline void fs_mount_ref_detach(struct fs_mount_ref *ref) {
    if (!ref || !ref->mounts) return;
    if (--ref->mounts == 0 && ref->last_unmount) {
        ref->detached = 1;
        ref->last_unmount(ref);
    }
}

#endif
