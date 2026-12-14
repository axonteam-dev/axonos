/* Direct-v5 autofs VFS bridge. */
#include <autofs_vfs.h>
#include <autofs_instance.h>
#include <mount_deferred.h>
#include <fs.h>
#include <heap.h>
#include <thread.h>
#include <process.h>
#include <ns.h>
#include <string.h>
#include <devfs.h>
#include <sysfs.h>

#if (defined(AUTOFS_PROTOCOL) && AUTOFS_PROTOCOL) || (defined(AUTOFS_FS) && AUTOFS_FS)
static struct fs_driver autofs_driver;
static int autofs_registered;
static int autofs_control_registered;

static struct fs_file *new_root_file(struct fs_mount_ref *ref, uint64_t device,
                                     const char *path)
{
    struct fs_file *f = kmalloc(sizeof(*f));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    if (path) {
        size_t n = strlen(path) + 1;
        char *copy = kmalloc(n);
        if (!copy) { kfree(f); return NULL; }
        memcpy(copy, path, n);
        f->path = copy;
    }
    f->fs_private = &autofs_driver;
    f->driver_private = ref; /* adopts caller's reference */
    f->mount_device = device;
    f->type = FS_TYPE_DIR;
    f->inode_kind_known = 1;
    f->refcount = 1;
    return f;
}

static void autofs_release(struct fs_file *f)
{
    struct fs_mount_ref *ref = f->driver_private;
    if (f->path) kfree((void *)f->path);
    kfree(f);
    fs_mount_ref_put(ref);
}

static int autofs_open(const char *path, struct fs_file **out)
{
    uint64_t device = 0;
    struct fs_mount_ref *ref = fs_get_mount_ref(path, &device);
    if (!ref)
        return fs_get_mount_driver(path) ? -11 : -1; /* changed or not handled */
    struct axon_autofs_mount *mount = axon_autofs_instance_runtime(ref);
    if (!mount) { fs_mount_ref_put(ref); return -11; }
    char root[256];
    if (fs_get_matching_mount_prefix(path, root, sizeof(root)) != 0) {
        fs_mount_ref_put(ref);
        return -11;
    }
    thread_t *t = thread_current();
    if (!t) { fs_mount_ref_put(ref); return -4; }
    uint32_t pid = (uint32_t)t->tid;
    uint32_t tgid = t->process ? ns_pid_local(t->process) : pid;
    /* Packet PID is userspace-visible, not the scheduler's slot number. */
    if (t->process && t->process->leader == t) pid = tgid;
    int rc = axon_autofs_mount_lookup(mount, (uint32_t)t->pgid,
                                       (uint32_t)device, 1, t->euid, t->egid,
                                       pid, tgid);
    if (rc == 1) {
        /* The daemon sees the root without triggering; no child dentries
         * are synthesized by a direct mount. */
        size_t len = strlen(root);
        if (strncmp(path, root, len) || (path[len] && strcmp(path + len, "/"))) {
            fs_mount_ref_put(ref);
            return -2;
        }
        struct fs_file *f = new_root_file(ref, device, NULL);
        if (!f) { fs_mount_ref_put(ref); return -12; }
        *out = f;
        return 0;
    }
    if (!rc) {
        struct fs_mount_ref *visible = fs_get_mount_ref(path, NULL);
        int changed = visible != ref;
        fs_mount_ref_put(visible);
        fs_mount_ref_put(ref);
        /* READY alone is not a mount. Follow only a changed mount layer. */
        return changed ? -11 : -2;
    }
    fs_mount_ref_put(ref);
    return rc;
}

static struct fs_driver_ops autofs_ops = {
    .name = "autofs",
    .open = autofs_open,
    .release = autofs_release,
    .open_returns_errno = 1,
    .open_rewalk_eagain = 1,
};
static struct fs_driver autofs_driver = { .ops = &autofs_ops };

int axon_autofs_vfs_register(void)
{
    /* Start from the kernel boot thread, not a userspace mount caller: a
     * kernel worker must not inherit and pin a userspace address space. */
    int start = mount_deferred_start();
    if (start) return start;
    int rc = fs_register_driver(&autofs_driver);
    if (!rc) __atomic_store_n(&autofs_registered, 1, __ATOMIC_RELEASE);
    return rc;
}

int axon_autofs_vfs_is_registered(void)
{
    return __atomic_load_n(&autofs_control_registered, __ATOMIC_ACQUIRE);
}

void axon_autofs_publish_sysfs(void)
{
    if (!axon_autofs_vfs_is_registered()) return;
    static const char device[] = "10:235\n";
    static const struct sysfs_attr dev = { .show = sysfs_show_const, .priv = (void *)device };
    if (sysfs_mkdir("/sys/class/misc") != 0) return;
    if (sysfs_mkdir("/sys/class/misc/autofs") != 0) return;
    (void)sysfs_create_file("/sys/class/misc/autofs/dev", &dev);
}

int axon_autofs_register(void)
{
    if (axon_autofs_vfs_is_registered()) return 0;
    int rc = axon_autofs_vfs_register();
    if (rc) return rc;
    rc = devfs_register_autofs_control();
    if (rc) return rc;
    __atomic_store_n(&autofs_control_registered, 1, __ATOMIC_RELEASE);
    axon_autofs_publish_sysfs();
    return 0;
}

int axon_autofs_vfs_mount(const char *path,
                          const struct axon_autofs_mount_options *options,
                          struct fs_file *pipe)
{
    if (!__atomic_load_n(&autofs_registered, __ATOMIC_ACQUIRE)) return -19;
    int error = 0;
    struct axon_autofs_instance *instance =
        axon_autofs_instance_create(options, pipe, &error);
    if (!instance) return error;
    struct fs_mount_ref *ref = axon_autofs_instance_ref(instance);
    if (fs_mount_with_ref(path, &autofs_driver, ref) != 0) {
        axon_autofs_instance_abandon(instance);
        return -16;
    }
    fs_mount_ref_put(ref); /* table owns its reference */
    return 0;
}

struct fs_file *axon_autofs_vfs_control_file(const char *path, uint32_t device,
                                              int *error)
{
    struct fs_mount_ref *ref = fs_get_mount_ref_by_device(path, device);
    if (!ref) { if (error) *error = -2; return NULL; }
    if (!axon_autofs_instance_runtime(ref)) {
        fs_mount_ref_put(ref);
        if (error) *error = -2;
        return NULL;
    }
    struct fs_file *f = new_root_file(ref, device, path);
    if (!f) fs_mount_ref_put(ref);
    if (error) *error = f ? 0 : -12;
    return f;
}

struct axon_autofs_mount *axon_autofs_vfs_file_runtime(struct fs_file *file)
{
    if (!file || file->fs_private != &autofs_driver) return NULL;
    return axon_autofs_instance_runtime(file->driver_private);
}
#endif
