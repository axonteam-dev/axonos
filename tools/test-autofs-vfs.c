/* Host test for direct-v5 VFS dispatch and retained control handles. */
#include <autofs_vfs.h>
#include <autofs_instance.h>
#include <thread.h>
#include <process.h>
#include <sysfs.h>
#include <ns.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static struct fs_mount_ref ref;
static struct axon_autofs_mount runtime;
static struct fs_driver *driver;
static thread_t task;
static process_t process;
static int lookup_result, visible = 1, cover_on_ready, released;
static uint64_t device = 7;
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
static void release_ref(struct fs_mount_ref *p) { (void)p; released++; }
int mount_deferred_start(void) { return 0; }
int devfs_register_autofs_control(void) { return 0; }
int sysfs_mkdir(const char *p) { (void)p; return 0; }
int sysfs_create_file(const char *p, const struct sysfs_attr *a)
{ (void)p; (void)a; return 0; }
ssize_t sysfs_show_const(char *buf, size_t size, void *priv)
{ (void)buf; (void)size; (void)priv; return 0; }
int fs_register_driver(struct fs_driver *p) { driver = p; return 0; }
struct fs_mount_ref *fs_get_mount_ref(const char *path, uint64_t *dev)
{
    (void)path;
    if (!visible) return NULL;
    assert(!fs_mount_ref_get(&ref));
    if (dev) *dev = device;
    return &ref;
}
struct fs_mount_ref *fs_get_mount_ref_by_device(const char *path, uint64_t dev)
{
    if (strcmp(path, "/trigger") || dev != device) return NULL;
    assert(!fs_mount_ref_get(&ref));
    return &ref;
}
struct fs_driver *fs_get_mount_driver(const char *path)
{ (void)path; return visible ? driver : NULL; }
int fs_get_matching_mount_prefix(const char *path, char *out, size_t size)
{ (void)path; assert(size > 8); strcpy(out, "/trigger"); return 0; }
thread_t *thread_current(void) { return &task; }
uint32_t ns_pid_local(const struct process *p) { (void)p; return 20; }
struct axon_autofs_mount *axon_autofs_instance_runtime(struct fs_mount_ref *p)
{ return p == &ref ? &runtime : NULL; }
int axon_autofs_mount_lookup(struct axon_autofs_mount *m, uint32_t pgid,
                             uint32_t dev, uint64_t ino, uint32_t uid,
                             uint32_t gid, uint32_t pid, uint32_t tgid)
{
    assert(m == &runtime && pgid == 42 && dev == device && ino == 1);
    assert(uid == 3 && gid == 4 && pid == 20 && tgid == 20);
    if (cover_on_ready) visible = 0;
    return lookup_result;
}
struct axon_autofs_instance *axon_autofs_instance_create(
    const struct axon_autofs_mount_options *o, struct fs_file *f, int *error)
{ (void)o; (void)f; *error = -12; return NULL; }
struct fs_mount_ref *axon_autofs_instance_ref(struct axon_autofs_instance *p)
{ (void)p; return &ref; }
void axon_autofs_instance_abandon(struct axon_autofs_instance *p) { (void)p; }
int fs_mount_with_ref(const char *p, struct fs_driver *d, struct fs_mount_ref *r)
{ (void)p; (void)d; (void)r; return 0; }

int main(void)
{
    fs_mount_ref_init(&ref, release_ref);
    task.tid = 20; task.pgid = 42; task.euid = 3; task.egid = 4;
    process.leader = &task; task.process = &process;
    task.tid = 99; /* scheduler slot must not escape in packet PID */
    assert(!axon_autofs_register() && driver && driver->ops->open);
    assert(axon_autofs_vfs_is_registered());
    struct fs_file *file = NULL;
    lookup_result = 1; /* daemon bypass */
    assert(driver->ops->open("/trigger", &file) == 0);
    assert(file && file->type == FS_TYPE_DIR && file->mount_device == device);
    assert(axon_autofs_vfs_file_runtime(file) == &runtime);
    driver->ops->release(file);
    assert(driver->ops->open("/trigger/missing", &file) == -2);
    lookup_result = -19;
    assert(driver->ops->open("/trigger", &file) == -19);
    lookup_result = 0; /* READY without a cover must not report success */
    assert(driver->ops->open("/trigger", &file) == -2);
    cover_on_ready = 1;
    assert(driver->ops->open("/trigger", &file) == -11);
    visible = 1;
    int error = 0;
    file = axon_autofs_vfs_control_file("/trigger", device, &error);
    assert(file && !error && !strcmp(file->path, "/trigger"));
    driver->ops->release(file);
    assert(!axon_autofs_vfs_control_file("/trigger", 8, &error) && error == -2);
    fs_mount_ref_put(&ref);
    assert(released == 1);
    puts("PASS: autofs VFS daemon bypass, errors, no false READY and control ref");
}
