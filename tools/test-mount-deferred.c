#include <mount_deferred.h>
#include <mount_ref.h>
#include <thread.h>
#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

enum { PRODUCERS = 4, PER_PRODUCER = 20000 };
struct object {
    struct fs_mount_ref ref;
    struct mount_deferred item;
    struct mount_deferred shutdown;
};
static int callbacks;
static int shutdowns;
static int finished;
static int fail_start = 1;
static _Thread_local int in_final_put;

/* This host test explicitly drains; it does not run a kernel scheduler. */
thread_t *thread_create(void (*entry)(void), const char *name)
{
    static thread_t fake;
    (void)entry; (void)name;
    if (fail_start) { fail_start = 0; return NULL; }
    return &fake;
}
void thread_sleep(uint32_t ms) { (void)ms; abort(); }

static void cleanup(struct mount_deferred *item)
{
    assert(!in_final_put);
    struct object *obj = (void *)((char *)item - offsetof(struct object, item));
    __atomic_add_fetch(&callbacks, 1, __ATOMIC_RELAXED);
    free(obj);
}
static void final_put(struct fs_mount_ref *ref)
{
    struct object *obj = (void *)((char *)ref - offsetof(struct object, ref));
    assert(mount_deferred_enqueue(&obj->item) == 0);
}
static void shutdown_run(struct mount_deferred *item)
{
    struct object *obj = (void *)((char *)item - offsetof(struct object, shutdown));
    __atomic_add_fetch(&shutdowns, 1, __ATOMIC_RELAXED);
    fs_mount_ref_put(&obj->ref);
}
static void last_unmount(struct fs_mount_ref *ref)
{
    struct object *obj = (void *)((char *)ref - offsetof(struct object, ref));
    assert(fs_mount_ref_get(ref) == 0); /* deferred shutdown holds a pin */
    assert(mount_deferred_enqueue(&obj->shutdown) == 0);
}
static void *produce(void *unused)
{
    (void)unused;
    for (int i = 0; i < PER_PRODUCER; i++) {
        struct object *obj = malloc(sizeof(*obj));
        assert(obj);
        fs_mount_ref_init(&obj->ref, final_put);
        mount_deferred_init(&obj->item, cleanup);
        in_final_put = 1;
        fs_mount_ref_put(&obj->ref);
        in_final_put = 0;
    }
    __atomic_add_fetch(&finished, 1, __ATOMIC_RELEASE);
    return NULL;
}
static void *consume(void *unused)
{
    (void)unused;
    while (__atomic_load_n(&finished, __ATOMIC_ACQUIRE) != PRODUCERS)
        mount_deferred_drain();
    mount_deferred_drain();
    return NULL;
}
int main(void)
{
    pthread_t producer[PRODUCERS], consumer;
    assert(mount_deferred_start() == -12);
    assert(mount_deferred_start() == 0);
    assert(mount_deferred_start() == 0);
    struct object *once = malloc(sizeof(*once));
    assert(once);
    mount_deferred_init(&once->item, cleanup);
    assert(mount_deferred_enqueue(&once->item) == 0);
    assert(mount_deferred_enqueue(&once->item) == -16);
    mount_deferred_drain();
    assert(callbacks == 1);
    struct object *managed = malloc(sizeof(*managed));
    assert(managed);
    fs_mount_ref_init(&managed->ref, final_put);
    fs_mount_ref_set_last_unmount(&managed->ref, last_unmount);
    mount_deferred_init(&managed->item, cleanup);
    mount_deferred_init(&managed->shutdown, shutdown_run);
    assert(fs_mount_ref_attach(&managed->ref) == 0);
    assert(fs_mount_ref_attach(&managed->ref) == 0); /* cloned namespace */
    fs_mount_ref_put(&managed->ref); /* creator */
    fs_mount_ref_detach(&managed->ref);
    fs_mount_ref_put(&managed->ref);
    assert(shutdowns == 0);
    fs_mount_ref_detach(&managed->ref);
    assert(fs_mount_ref_attach(&managed->ref) == -1);
    fs_mount_ref_put(&managed->ref);
    mount_deferred_drain(); /* last-unmount callback */
    assert(shutdowns == 1 && callbacks == 1);
    mount_deferred_drain(); /* cleanup after shutdown */
    assert(callbacks == 2);
    assert(!pthread_create(&consumer, NULL, consume, NULL));
    for (int i = 0; i < PRODUCERS; i++)
        assert(!pthread_create(&producer[i], NULL, produce, NULL));
    for (int i = 0; i < PRODUCERS; i++)
        assert(!pthread_join(producer[i], NULL));
    assert(!pthread_join(consumer, NULL));
    assert(callbacks == 2 + PRODUCERS * PER_PRODUCER);
    puts("PASS: mount deferred final release, duplicate rejection and concurrent producers");
}
