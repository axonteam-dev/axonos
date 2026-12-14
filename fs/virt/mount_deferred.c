/* IRQ-safe one-shot reclamation for namespace-owned filesystem objects. */
#include <mount_deferred.h>
#include <thread.h>

static struct mount_deferred *pending;
/* 0: not started, 1: startup in progress, 2: worker created. */
static int worker_state;

void mount_deferred_init(struct mount_deferred *item,
                         void (*run)(struct mount_deferred *))
{
    if (!item) return;
    item->next = 0;
    item->run = run;
    item->queued = 0;
}

int mount_deferred_enqueue(struct mount_deferred *item)
{
    if (!item || !item->run) return -22;
    int expected = 0;
    if (!__atomic_compare_exchange_n(&item->queued, &expected, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return -16;
    struct mount_deferred *head = __atomic_load_n(&pending, __ATOMIC_ACQUIRE);
    do {
        item->next = head;
    } while (!__atomic_compare_exchange_n(&pending, &head, item, 1,
                                           __ATOMIC_RELEASE, __ATOMIC_ACQUIRE));
    return 0;
}

void mount_deferred_drain(void)
{
    struct mount_deferred *item = __atomic_exchange_n(&pending, 0, __ATOMIC_ACQUIRE);
    while (item) {
        struct mount_deferred *next = item->next;
        void (*run)(struct mount_deferred *) = item->run;
        /* run() may free item. Do not access it after the call. */
        run(item);
        item = next;
    }
}

static void mount_deferred_worker(void)
{
    for (;;) {
        mount_deferred_drain();
        /* Polling is bounded and cannot lose an enqueue at the sleep edge. */
        thread_sleep(50);
    }
}

int mount_deferred_start(void)
{
    int expected = 0;
    if (!__atomic_compare_exchange_n(&worker_state, &expected, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == 2 ? 0 : -11;
    if (!thread_create(mount_deferred_worker, "mount-reaper")) {
        __atomic_store_n(&worker_state, 0, __ATOMIC_RELEASE);
        return -12;
    }
    __atomic_store_n(&worker_state, 2, __ATOMIC_RELEASE);
    return 0;
}
