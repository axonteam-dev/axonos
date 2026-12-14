/* Host-only lifecycle test of the actual autofs instance and deferred queue. */
#include <autofs_instance.h>
#include <autofs_wait.h>
#include <mount_deferred.h>
#include <thread.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int freed, shutdown_wakes;
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { freed++; free(p); }
void klogprintf(const char *fmt, ...) { (void)fmt; abort(); }
thread_t *thread_create(void (*entry)(void), const char *name)
{ static thread_t fake; (void)entry; (void)name; return &fake; }
void thread_sleep(uint32_t ms) { (void)ms; abort(); }
void fs_file_get(struct fs_file *f) { f->refcount++; }
void fs_file_free(struct fs_file *f) { f->refcount--; }
int kernel_pipe_write_packet(struct fs_file *f, const void *p, size_t n)
{ (void)f; (void)p; (void)n; return 0; }
static void lock(void *p) { (void)p; }
static void unlock(void *p) { (void)p; }
static void wake(void *p, uint32_t token) { (void)p; (void)token; }
static int wait_token(void *p, uint32_t token) { (void)p; (void)token; return -4; }
static int wait_pipe(void *p, struct fs_file *f) { (void)p; (void)f; return -4; }
static void shutdown_wake(void *p) { (void)p; shutdown_wakes++; }
void axon_autofs_wait_init(struct axon_autofs_wait *w) { memset(w, 0, sizeof(*w)); }
const struct axon_autofs_mount_ops *axon_autofs_wait_ops(void)
{
    static const struct axon_autofs_mount_ops ops = {
        lock, unlock, wake, wait_token, wait_pipe, shutdown_wake
    };
    return &ops;
}

int main(void)
{
    struct axon_autofs_mount_options opts = {
        .pipe_fd = 3, .pgrp = 42, .min_proto = 5, .max_proto = 5
    };
    struct fs_file pipe = { .type = FS_TYPE_PIPE, .refcount = 1,
                            .fs_private = PIPE_END_WRITE };
    int error = 999;
    struct axon_autofs_instance *obj = axon_autofs_instance_create(&opts, &pipe, &error);
    assert(obj && !error && pipe.refcount == 2);
    struct fs_mount_ref *ref = axon_autofs_instance_ref(obj);
    struct axon_autofs_mount *runtime = axon_autofs_instance_runtime(ref);
    assert(runtime && !runtime->shutting_down);
    assert(fs_mount_ref_attach(ref) == 0);
    assert(fs_mount_ref_attach(ref) == 0); /* cloned namespace */
    fs_mount_ref_put(ref); /* creator */
    assert(fs_mount_ref_get(ref) == 0); /* blocked lookup / open control fd */
    fs_mount_ref_detach(ref); fs_mount_ref_put(ref);
    mount_deferred_drain();
    assert(!runtime->shutting_down && !shutdown_wakes);
    fs_mount_ref_detach(ref); fs_mount_ref_put(ref);
    mount_deferred_drain();
    assert(runtime->shutting_down && shutdown_wakes == 1);
    assert(pipe.refcount == 2 && freed == 0);
    fs_mount_ref_put(ref); /* lookup/control fd leaves */
    mount_deferred_drain();
    assert(pipe.refcount == 1 && freed == 1);

    obj = axon_autofs_instance_create(&opts, &pipe, &error);
    assert(obj && !error && pipe.refcount == 2);
    axon_autofs_instance_abandon(obj);
    mount_deferred_drain(); /* shutdown */
    mount_deferred_drain(); /* cleanup */
    assert(pipe.refcount == 1 && freed == 2);
    opts.pipe_fd = -1;
    obj = axon_autofs_instance_create(&opts, &pipe, &error);
    assert(!obj && error == -22 && pipe.refcount == 1 && freed == 3);
    puts("PASS: autofs instance cloned mounts, shutdown, held fd and failed publication");
}
