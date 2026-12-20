#include <pagecache.h>
#include <frame.h>
#include <paging.h>
#include <spinlock.h>
#include <heap.h>
#include <string.h>
#include <mm.h>
#include <thread.h>
#include <debug.h>
#include <klog.h>

#define PAGECACHE_BUCKETS 512
#define PAGECACHE_MAX     32768
#define PAGECACHE_RECLAIM_SCAN 64

struct pagecache_ent {
    uint64_t backing_id;
    uint64_t generation;
    uint64_t page_index;
    uint64_t pa;
    uint64_t last_used;
    int dsm;                   
    struct pagecache_ent *next;
    struct pagecache_ent *clock_next, *clock_prev;
    unsigned referenced;
};

static spinlock_t g_pc_lock;
static struct pagecache_ent *g_pc_bucket[PAGECACHE_BUCKETS];
static int g_pc_count;
static uint64_t g_pc_tick;
/* Separate from hash chains: invalidation can remove any entry without
 * leaving a dangling reclaim cursor. Protected by g_pc_lock. */
static struct pagecache_ent *g_pc_clock;

size_t pagecache_cached_pages(void)
{
    unsigned long irqf;
    size_t count;
    acquire_irqsave(&g_pc_lock, &irqf);
    count = (size_t)g_pc_count;
    release_irqrestore(&g_pc_lock, irqf);
    return count;
}

static int g_pc_trace;
#define PC_TRACE_MAX 1500
static int g_pc_inv_left = 800;
static void pc_trace_one(const char *tag, unsigned long pid, uint64_t bid,
                         uint64_t gen, uint64_t pg, uint64_t extra1,
                         uint64_t extra2)
{
    if (g_pc_trace < PC_TRACE_MAX)
        klogprintf_logonly("pc[%s] pid=%lu bid=0x%llx gen=%llu pg=0x%llx a=0x%llx b=0x%llx\n",
                tag, pid, (unsigned long long)bid, (unsigned long long)gen,
                (unsigned long long)pg, (unsigned long long)extra1,
                (unsigned long long)extra2);
    g_pc_trace++;
}

static unsigned pc_hash(uint64_t backing_id, uint64_t generation, uint64_t page_index)
{
    uint64_t h = backing_id ^ (generation * 0x9E3779B97F4A7C15ULL) ^
                 (page_index * 0xBF58476D1CE4E5B9ULL);
    return (unsigned)(h & (PAGECACHE_BUCKETS - 1u));
}

static struct pagecache_ent *pc_find_locked(uint64_t backing_id, uint64_t generation,
                                              uint64_t page_index)
{
    unsigned b = pc_hash(backing_id, generation, page_index);
    struct pagecache_ent *e;
    for (e = g_pc_bucket[b]; e; e = e->next) {
        if (e->backing_id == backing_id && e->generation == generation &&
            e->page_index == page_index)
            return e;
    }
    return NULL;
}

void pagecache_zero_from(uint64_t backing_id, uint64_t file_off)
{
    if (!backing_id)
        return;
    uint64_t first_page = file_off >> 12;
    size_t first_offset = (size_t)(file_off & 4095u);
    for (unsigned i = 0; i < PAGECACHE_BUCKETS; i++) {
        mm_dm_ctx_t dm = mm_enter_direct_map();
        unsigned long irqf;
        acquire_irqsave(&g_pc_lock, &irqf);
        for (struct pagecache_ent *e = g_pc_bucket[i]; e; e = e->next) {
            if (e->backing_id != backing_id || e->page_index < first_page)
                continue;
            size_t start = e->page_index == first_page ? first_offset : 0;
            memset((uint8_t *)(uintptr_t)e->pa + start, 0, 4096u - start);
        }
        release_irqrestore(&g_pc_lock, irqf);
        mm_leave_direct_map(dm);
    }
}

/* A cached frame can be shared by processes independently of the filesystem's
 * own storage. These helpers transfer only overlapping cached bytes and never
 * create pages. Callers must serialize against inode mutation and pass kernel
 * buffers. Limit each IRQ-disabled section to at most one page. */
static int pc_copy_present(uint64_t backing_id, uint64_t generation,
                           uint64_t file_off, void *buffer, size_t length,
                           int update)
{
    if (!backing_id || (!buffer && length) ||
        (uint64_t)length > UINT64_MAX - file_off)
        return -1;
    size_t done = 0;
    while (done < length) {
        uint64_t pos = file_off + (uint64_t)done;
        size_t in_page = (size_t)(pos & 4095u);
        size_t n = 4096u - in_page;
        if (n > length - done)
            n = length - done;
        mm_dm_ctx_t dm = mm_enter_direct_map();
        unsigned long irqf;
        acquire_irqsave(&g_pc_lock, &irqf);
        struct pagecache_ent *entry =
            pc_find_locked(backing_id, generation, pos >> 12);
        if (entry) {
            uint8_t *cached = (uint8_t *)(uintptr_t)entry->pa + in_page;
            uint8_t *user_buf = (uint8_t *)buffer + done;
            if (update)
                memcpy(cached, user_buf, n);
            else
                memcpy(user_buf, cached, n);
            entry->referenced = 1;
            entry->last_used = ++g_pc_tick;
        }
        release_irqrestore(&g_pc_lock, irqf);
        mm_leave_direct_map(dm);
        done += n;
    }
    return 0;
}

int pagecache_overlay_present(uint64_t backing_id, uint64_t generation,
                              uint64_t file_off, void *buffer, size_t length)
{
    return pc_copy_present(backing_id, generation, file_off, buffer, length, 0);
}

int pagecache_update_present(uint64_t backing_id, uint64_t generation,
                             uint64_t file_off, const void *buffer, size_t length)
{
    return pc_copy_present(backing_id, generation, file_off, (void *)buffer, length, 1);
}

/* A short read need not mean EOF. Reject missing bytes instead of caching a
 * partly initialized page, but keep reading when a filesystem makes progress. */
static int pc_read_exact(struct fs_file *file, void *page, size_t n, uint64_t offset)
{
    size_t done = 0;
    while (done < n) {
        ssize_t nr = fs_read(file, (char *)page + done, n - done,
                             (size_t)(offset + done));
        if (nr <= 0 || (size_t)nr > n - done)
            return -1;
        done += (size_t)nr;
    }
    return 0;
}

static void pc_clock_add_locked(struct pagecache_ent *e)
{
    e->referenced = 1;
    if (!g_pc_clock) {
        e->clock_next = e->clock_prev = e;
        g_pc_clock = e;
    } else {
        e->clock_next = g_pc_clock;
        e->clock_prev = g_pc_clock->clock_prev;
        e->clock_prev->clock_next = e;
        g_pc_clock->clock_prev = e;
    }
}

static void pc_clock_remove_locked(struct pagecache_ent *e)
{
    if (e->clock_next == e) {
        g_pc_clock = NULL;
    } else {
        if (g_pc_clock == e) g_pc_clock = e->clock_next;
        e->clock_prev->clock_next = e->clock_next;
        e->clock_next->clock_prev = e->clock_prev;
    }
}

static int pc_evict_one_locked(void)
{
    /* A large GUI can pin the whole cache through mmap. A full oldest-page
     * search per miss then becomes quadratic, with IRQs off throughout.
     * CLOCK gives recently used pages a second chance and bounds each
     * insertion's reclaim work, including the all-pinned case. */
    unsigned budget = g_pc_count < PAGECACHE_RECLAIM_SCAN
        ? (unsigned)g_pc_count : PAGECACHE_RECLAIM_SCAN;
    while (budget-- && g_pc_clock) {
        struct pagecache_ent *e = g_pc_clock;
        g_pc_clock = e->clock_next;
        if (e->dsm) continue;
        if (e->referenced) {
            e->referenced = 0;
            continue;
        }
        if (frame_refcount(e->pa) != 1u) continue;
        unsigned b = pc_hash(e->backing_id, e->generation, e->page_index);
        struct pagecache_ent **pp = &g_pc_bucket[b];
        while (*pp && *pp != e) pp = &(*pp)->next;
        if (!*pp) continue;
        *pp = e->next;
        pc_clock_remove_locked(e);
        g_pc_count--;
        frame_release(e->pa);
        kfree(e);
        return 0;
    }
    return -1;
}

int pagecache_get(struct fs_file *file, uint64_t file_off, uint64_t *pa_out)
{
    uint64_t backing_id;
    uint64_t generation;
    uint64_t page_index;
    uint64_t aligned;
    unsigned long irqf;
    struct pagecache_ent *hit;
    void *page;
    uint64_t pa;
    size_t n;
    int rc = -1;
    mm_dm_ctx_t dm;
    int shmfile;
    unsigned long tr_pid;
    uint64_t tr_page_off;
    uint64_t tr_size, tr_n;
    unsigned long long tr_a8;
    int tr_miss;

    if (!file || !pa_out || file->backing_id == 0)
        return -1;
    {
        static int pcget_dbg_left = 120;
        if (pcget_dbg_left-- > 0)
            klogprintf_logonly("pcget pid=%lu bid=0x%llx off=0x%llx path=%s\n",
                (unsigned long)(thread_current() ? thread_current()->linux_tgid : 0),
                (unsigned long long)file->backing_id,
                (unsigned long long)file_off,
                file->path ? file->path : "?");
    }
    shmfile = (file->path && (strstr(file->path, "/PostgreSQL.") != NULL));
    aligned = file_off & ~0xFFFULL;
    backing_id = file->backing_id;
    /*
     * Resolve the LIVE inode generation through the fs driver, not the
     * handle snapshot: after a write(2)/ftruncate bumps the generation the
     * cache entries are re-stamped, and a stale backing_gen lookup would
     * MISS and re-read the file (zeros for a posix_fallocate'd MAP_SHARED
     * file) instead of the coherent frame.
     */
    generation = fs_current_generation(file);
    if (shmfile && generation != file->backing_gen) {
        static int pc_stale_left = 512;
        if (pc_stale_left-- > 0)
            klogprintf_logonly("pc[STALE] pid=%lu bid=0x%llx filegen=%llu livegen=%llu pg=0x%llx\n",
                    thread_current() ?
                        (unsigned long)thread_current()->linux_tgid : 0UL,
                    (unsigned long long)backing_id,
                    (unsigned long long)file->backing_gen,
                    (unsigned long long)generation,
                    (unsigned long long)(aligned >> 12));
    }
    page_index = aligned >> 12;
    tr_pid = 0;
    tr_page_off = aligned;
    tr_size = file ? file->size : 0;
    tr_n = 0;
    tr_a8 = 0;
    tr_miss = 0;
    if (shmfile && thread_current())
        tr_pid = (unsigned long)thread_current()->linux_tgid;

    /*
     * MAP_SHARED mmap unmaps the process identity window first. PMM frames
     * and the object heap live in that VA==PA range, so fill must run under
     * swapper CR3 (same rule as mm_map_user_page).
     */
    dm = mm_enter_direct_map();

    acquire_irqsave(&g_pc_lock, &irqf);
    hit = pc_find_locked(backing_id, generation, page_index);
    if (hit) {
        if (frame_retain(hit->pa) != 0) {
            release_irqrestore(&g_pc_lock, irqf);
            goto out;
        }
        hit->last_used = ++g_pc_tick;
        hit->referenced = 1;
        *pa_out = hit->pa;
        release_irqrestore(&g_pc_lock, irqf);
        if (shmfile) {
            pc_trace_one("HIT", tr_pid, backing_id, generation, page_index,
                         (uint64_t)hit->pa, (uint64_t)frame_refcount(hit->pa));
            const uint64_t *w = (const uint64_t *)(uintptr_t)hit->pa;
            pc_trace_one("HIT a8", 0, w[0],
                         ((uint64_t)frame_refcount(hit->pa) << 32) |
                             (generation & 0xffffffffULL),
                         page_index, backing_id, w[1]);
        }
        rc = 0;
        goto out;
    }
    release_irqrestore(&g_pc_lock, irqf);

    page = frame_alloc_zero();
    if (!page)
        goto out;
    pa = (uint64_t)(uintptr_t)page;
    n = (size_t)PAGE_SIZE_4K;
    if (aligned >= (uint64_t)file->size)
        n = 0;
    else if ((uint64_t)n > (uint64_t)file->size - aligned)
        n = (size_t)((uint64_t)file->size - aligned);
    if (n > 0) {
        if (pc_read_exact(file, page, n, aligned) != 0) {
            frame_release(pa);
            goto out;
        }
    }
    if (shmfile) {
        tr_miss = 1;
        memcpy(&tr_a8, page, sizeof(tr_a8));
        tr_n = n;
    }

    acquire_irqsave(&g_pc_lock, &irqf);
    hit = pc_find_locked(backing_id, generation, page_index);
    if (hit) {
        if (frame_retain(hit->pa) != 0) {
            release_irqrestore(&g_pc_lock, irqf);
            frame_release(pa);
            goto out;
        }
        hit->last_used = ++g_pc_tick;
        hit->referenced = 1;
        *pa_out = hit->pa;
        release_irqrestore(&g_pc_lock, irqf);
        frame_release(pa);
        rc = 0;
        goto out;
    }
    if (g_pc_count >= PAGECACHE_MAX)
        (void)pc_evict_one_locked();
    {
        struct pagecache_ent *ent = (struct pagecache_ent *)kmalloc(sizeof(*ent));
        if (ent) {
            unsigned b = pc_hash(backing_id, generation, page_index);
            ent->backing_id = backing_id;
            ent->generation = generation;
            ent->page_index = page_index;
            ent->pa = pa;
            ent->last_used = ++g_pc_tick;
            ent->dsm = shmfile ? 1 : 0;
            ent->next = g_pc_bucket[b];
            g_pc_bucket[b] = ent;
            pc_clock_add_locked(ent);
            g_pc_count++;
            if (frame_retain(pa) != 0) {
                release_irqrestore(&g_pc_lock, irqf);
                frame_release(pa);
                goto out;
            }
            *pa_out = pa;
            release_irqrestore(&g_pc_lock, irqf);
            rc = 0;
            goto out;
        }
    }
    /*
     * Heap exhausted for a cache entry: a MAP_SHARED caller MUST NOT get a
     * private frame (the next attach would read divergent data), so fail the
     * fault instead of corrupting shared memory.
     */
    release_irqrestore(&g_pc_lock, irqf);
    frame_release(pa);
    rc = -1;
out:
    if (shmfile && tr_miss)
        pc_trace_one("MISS pid", tr_pid, backing_id, generation, page_index,
                     tr_page_off, ((uint64_t)tr_n << 32) | (tr_size & 0xffffffffULL));
    if (shmfile && tr_miss) {
        const uint64_t *w = (const uint64_t *)(uintptr_t)pa;
        pc_trace_one("MISS a8", 0, tr_a8, ((uint64_t)tr_n << 32) | (tr_size & 0xffffffffULL),
                     backing_id, generation, w[1]);
        pc_trace_one("MISS pa", tr_pid, backing_id, generation, page_index,
                     (uint64_t)(uintptr_t)pa, frame_refcount(pa));
    }
    mm_leave_direct_map(dm);
    return rc;
}

void pagecache_invalidate(uint64_t backing_id, uint64_t new_generation)
{
    unsigned long irqf;
    int i;
    int n_dsm = 0, n_drop = 0, n_keep = 0, n_restamp = 0;
    struct pagecache_ent *restamped = NULL;

    if (!backing_id)
        return;
    acquire_irqsave(&g_pc_lock, &irqf);
    for (i = 0; i < PAGECACHE_BUCKETS; i++) {
        struct pagecache_ent **pp = &g_pc_bucket[i];
        while (*pp) {
            struct pagecache_ent *e = *pp;
            if (e->backing_id == backing_id) {
                if (e->dsm) {
                    n_dsm++;
                    if (new_generation && e->generation != new_generation) {
                        *pp = e->next;
                        e->generation = new_generation;
                        e->next = restamped;
                        restamped = e;
                        n_restamp++;
                    } else {
                        pp = &e->next;
                    }
                } else if (frame_refcount(e->pa) == 1u) {
                    n_drop++;
                    *pp = e->next;
                    pc_clock_remove_locked(e);
                    g_pc_count--;
                    frame_release(e->pa);
                    kfree(e);
                } else {
                    n_keep++;
                    if (new_generation && e->generation != new_generation) {
                        *pp = e->next;
                        e->generation = new_generation;
                        e->next = restamped;
                        restamped = e;
                        n_restamp++;
                    } else {
                        pp = &e->next;
                    }
                }
            } else {
                pp = &e->next;
            }
        }
    }
    /* Generation participates in pc_hash. Reinsert only after scanning all
     * buckets so moved entries are neither lost nor visited a second time. */
    while (restamped) {
        struct pagecache_ent *e = restamped;
        unsigned b = pc_hash(e->backing_id, e->generation, e->page_index);
        restamped = e->next;
        e->next = g_pc_bucket[b];
        g_pc_bucket[b] = e;
    }
    release_irqrestore(&g_pc_lock, irqf);
    /*
     * pc[INV] is capped so boot noise (pid 0 churning /dev/shm/proc ino 0xe,
     * invalidating absent entries) can no longer exhaust the budget and hide
     * real per-segment invalidations.  Only log when the invalidate actually
     * touched pagecache entries (dsm keep, drop, or restamp), and dump the
     * control-frame qwords when a DSM entry was involved so we can correlate
     * whether segment_handles[] content survives.
     */
    if (g_pc_inv_left > 0 && (n_dsm || n_drop || n_keep || n_restamp)) {
        g_pc_inv_left--;
        if (n_dsm) {
            const uint64_t *w = NULL;
            unsigned long fl2;
            acquire_irqsave(&g_pc_lock, &fl2);
            for (i = 0; i < PAGECACHE_BUCKETS && !w; i++) {
                struct pagecache_ent *e = g_pc_bucket[i];
                while (e) {
                    if (e->backing_id == backing_id && e->dsm) {
                        w = (const uint64_t *)(uintptr_t)e->pa;
                        break;
                    }
                    e = e->next;
                }
            }
            if (w) {
                klogprintf_logonly("pc[INV] pid=%lu bid=0x%llx newgen=%llu dsm=%d drop=%d keep=%d restamp=%d count=%d q0=0x%llx q1=0x%llx q2=0x%llx q3=0x%llx\n",
                        thread_current() ?
                            (unsigned long)thread_current()->linux_tgid : 0UL,
                        (unsigned long long)backing_id,
                        (unsigned long long)new_generation,
                        n_dsm, n_drop, n_keep, n_restamp, g_pc_count,
                        (unsigned long long)w[0], (unsigned long long)w[1],
                        (unsigned long long)w[2], (unsigned long long)w[3]);
                release_irqrestore(&g_pc_lock, fl2);
            } else {
                release_irqrestore(&g_pc_lock, fl2);
                klogprintf_logonly("pc[INV] pid=%lu bid=0x%llx newgen=%llu dsm=%d drop=%d keep=%d restamp=%d count=%d\n",
                        thread_current() ?
                            (unsigned long)thread_current()->linux_tgid : 0UL,
                        (unsigned long long)backing_id,
                        (unsigned long long)new_generation,
                        n_dsm, n_drop, n_keep, n_restamp, g_pc_count);
            }
        } else {
            klogprintf_logonly("pc[INV] pid=%lu bid=0x%llx newgen=%llu dsm=%d drop=%d keep=%d restamp=%d count=%d\n",
                    thread_current() ?
                        (unsigned long)thread_current()->linux_tgid : 0UL,
                    (unsigned long long)backing_id,
                    (unsigned long long)new_generation,
                    n_dsm, n_drop, n_keep, n_restamp, g_pc_count);
        }
    }
}
