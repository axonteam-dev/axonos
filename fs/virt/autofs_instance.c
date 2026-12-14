/* Lifetime and asynchronous teardown of a direct autofs mount instance. */
#include <autofs_instance.h>
#include <autofs_wait.h>
#include <mount_deferred.h>
#include <heap.h>
#include <string.h>
#include <stddef.h>
#include <klog.h>

#if (defined(AUTOFS_PROTOCOL) && AUTOFS_PROTOCOL) || (defined(AUTOFS_FS) && AUTOFS_FS)
#define AUTOFS_INSTANCE_SLOTS 64

struct axon_autofs_instance {
    struct fs_mount_ref ref;
    struct mount_deferred shutdown;
    struct mount_deferred cleanup;
    struct axon_autofs_wait wait;
    struct axon_autofs_mount mount;
    struct axon_autofs_slot slots[AUTOFS_INSTANCE_SLOTS];
};

static struct axon_autofs_instance *from_ref(struct fs_mount_ref *ref)
{
    return (void *)((char *)ref - offsetof(struct axon_autofs_instance, ref));
}

static void instance_cleanup(struct mount_deferred *item)
{
    struct axon_autofs_instance *instance =
        (void *)((char *)item - offsetof(struct axon_autofs_instance, cleanup));
    if (axon_autofs_mount_destroy(&instance->mount) != 0) {
        /* Invariant violation: a user entered without holding the mount ref.
         * Leak rather than free a live runtime or its retained pipe. */
        klogprintf("autofs: refusing to free busy mount instance\n");
        return;
    }
    kfree(instance);
}

static void instance_final_put(struct fs_mount_ref *ref)
{
    struct axon_autofs_instance *instance = from_ref(ref);
    (void)mount_deferred_enqueue(&instance->cleanup);
}

static void instance_shutdown(struct mount_deferred *item)
{
    struct axon_autofs_instance *instance =
        (void *)((char *)item - offsetof(struct axon_autofs_instance, shutdown));
    axon_autofs_mount_shutdown(&instance->mount);
    /* The shutdown pin was reserved before the mount was published. */
    fs_mount_ref_put(&instance->ref);
}

static void instance_last_unmount(struct fs_mount_ref *ref)
{
    struct axon_autofs_instance *instance = from_ref(ref);
    (void)mount_deferred_enqueue(&instance->shutdown);
}

struct axon_autofs_instance *
axon_autofs_instance_create(const struct axon_autofs_mount_options *options,
                            struct fs_file *pipe, int *error)
{
    int rc = mount_deferred_start();
    if (rc) {
        if (error) *error = rc;
        return NULL;
    }
    struct axon_autofs_instance *instance = kmalloc(sizeof(*instance));
    if (!instance) {
        if (error) *error = -12;
        return NULL;
    }
    memset(instance, 0, sizeof(*instance));
    axon_autofs_wait_init(&instance->wait);
    rc = axon_autofs_mount_init(&instance->mount, instance->slots,
                                AUTOFS_INSTANCE_SLOTS, options, pipe,
                                axon_autofs_wait_ops(), &instance->wait);
    if (rc) {
        kfree(instance);
        if (error) *error = rc;
        return NULL;
    }
    fs_mount_ref_init(&instance->ref, instance_final_put);
    fs_mount_ref_set_last_unmount(&instance->ref, instance_last_unmount);
    mount_deferred_init(&instance->shutdown, instance_shutdown);
    mount_deferred_init(&instance->cleanup, instance_cleanup);
    /* Guaranteed shutdown reference: last_unmount cannot fail due to an
     * overflowing concurrent reference count. */
    (void)fs_mount_ref_get(&instance->ref);
    if (error) *error = 0;
    return instance;
}

struct fs_mount_ref *axon_autofs_instance_ref(struct axon_autofs_instance *instance)
{
    return instance ? &instance->ref : NULL;
}

struct axon_autofs_mount *axon_autofs_instance_runtime(struct fs_mount_ref *ref)
{
    if (!ref || ref->release != instance_final_put) return NULL;
    return &from_ref(ref)->mount;
}

void axon_autofs_instance_abandon(struct axon_autofs_instance *instance)
{
    if (!instance) return;
    /* Caller guarantees that this instance was never published. */
    instance_last_unmount(&instance->ref);
    fs_mount_ref_put(&instance->ref);
}
#endif
