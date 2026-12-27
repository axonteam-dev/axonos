#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <fs.h>
#include <ext2.h>
#include <ramfs.h>
#include <pagecache.h>
#include <heap.h>
#include <stat.h>
#include <thread.h>
#include <process.h>
#include <vga.h>
#include <spinlock.h>
#include <klog.h>
#include <timekeeping.h>
#include <xattr.h>
#include <ns.h>
#include <pmm.h>
#include <ram_page_pool.h>

#ifndef ENODATA
#define ENODATA 61
#endif
#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef ENOMEM
#define ENOMEM 12
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#ifndef EEXIST
#define EEXIST 17
#endif
#ifndef ERANGE
#define ERANGE 34
#endif
#ifndef E2BIG
#define E2BIG 7
#endif
#ifndef EISDIR
#define EISDIR 21
#endif
#ifndef EACCES
#define EACCES 13
#endif
#ifndef EFAULT
#define EFAULT 14
#endif
#ifndef EXDEV
#define EXDEV 18
#endif
#ifndef ENOSPC
#define ENOSPC 28
#endif

#define RAMFS_DATA_CHUNK_SIZE 4096u
#define RAMFS_CHUNKIFY_THRESHOLD (1u * 1024u * 1024u)

static spinlock_t ramfs_storage_lock;
static uint64_t ramfs_limit_pages; /* Set at live-root mount, before userspace. */
static uint64_t ramfs_used_pages;

void ramfs_limit_live_storage(void)
{
    uint64_t pages = pmm_total_pages() + heap_total_bytes() / RAMFS_DATA_CHUNK_SIZE;
#if defined(AXON_EXPERIMENTAL_DIRECT_MAP) && AXON_EXPERIMENTAL_DIRECT_MAP
    pages += ramfs_high_page_total_pages();
#endif
    ramfs_limit_pages = pages > 1 ? pages / 2 : 1;
}

int ramfs_live_storage_blocks(uint64_t *total, uint64_t *free_blocks)
{
    unsigned long flags;
    if (!ramfs_limit_pages)
        return 0;
    acquire_irqsave(&ramfs_storage_lock, &flags);
    *total = ramfs_limit_pages;
    *free_blocks = ramfs_used_pages < ramfs_limit_pages ?
                   ramfs_limit_pages - ramfs_used_pages : 0;
    release_irqrestore(&ramfs_storage_lock, flags);
    return 1;
}

static int ramfs_charge_page(void)
{
    unsigned long flags;
    acquire_irqsave(&ramfs_storage_lock, &flags);
    if (ramfs_limit_pages && ramfs_used_pages >= ramfs_limit_pages) {
        release_irqrestore(&ramfs_storage_lock, flags);
        return -ENOSPC;
    }
    ramfs_used_pages++;
    release_irqrestore(&ramfs_storage_lock, flags);
    return 0;
}

static void ramfs_uncharge_page(void)
{
    unsigned long flags;
    acquire_irqsave(&ramfs_storage_lock, &flags);
    ramfs_used_pages--;
    release_irqrestore(&ramfs_storage_lock, flags);
}

struct ramfs_data_chunk {
    size_t index;
    char *data;
    int from_pmm;
#if defined(AXON_EXPERIMENTAL_DIRECT_MAP) && AXON_EXPERIMENTAL_DIRECT_MAP
    struct ram_page high_page;
#endif
    struct ramfs_data_chunk *next;
};

struct ramfs_xattr {
    char *name;
    void *value;
    size_t size;
    struct ramfs_xattr *next;
};

struct ramfs_node {
    char *name;
    int is_dir;
    int is_memfd;
    char *data;
    int data_borrowed;
    size_t size;
    size_t capacity;
    int chunked;
    struct ramfs_data_chunk *chunks;
    struct ramfs_data_chunk *chunks_tail;
    struct ramfs_data_chunk *chunks_cursor;
    /* Serialize read/write/size for this file (SMP + kernel klog vs userspace write). */
    spinlock_t io_lock;
    unsigned long ino;
    unsigned int mode;
    unsigned int uid;
    unsigned int gid;
    unsigned int nlink;
    unsigned int open_count; /* open fds; unlink must not free while > 0 */
    time_t atime;
    time_t mtime;
    time_t ctime;
    struct ramfs_xattr *xattrs; /* inode-owned extended attributes */
    struct ramfs_node *parent;
    struct ramfs_node *children; /* linked list of children */
    struct ramfs_node *next; /* sibling */
    struct ramfs_node *link_target; /* if set, this is a hard link to that node */
    uint64_t generation;
};

/* forward declarations for functions used before definitions */
static void ramfs_free_node_shallow(struct ramfs_node *n);
static struct ramfs_node *ramfs_find_child(struct ramfs_node *parent, const char *name);
static struct ramfs_node *ramfs_lookup(const char *path);
static void ramfs_release(struct fs_file *file);
static void ramfs_unlink_from_parent(struct ramfs_node *n);
static void ramfs_maybe_free_inode(struct ramfs_node *n);

struct ramfs_file_handle {
    struct ramfs_node *node;
};

static struct fs_driver ramfs_driver;
static struct fs_driver_ops ramfs_ops;
static struct ramfs_node *ramfs_root = NULL;
static uint32_t ramfs_next_inode = 10;
static time_t ramfs_now(void) {
    int64_t sec;
    ktime_get_real_ts64(&sec, NULL);
    return (time_t)sec;
}
static int ramfs_diag_left = 400;
static int ramfs_diag_pg(const char *path, const char *name)
{
    if (name && strstr(name, "PostgreSQL."))
        return 1;
    if (path && strstr(path, "PostgreSQL."))
        return 1;
    return 0;
}
/* Serialize ramfs namespace operations (children lists, rename/remove/create).
   Git performs parallel file operations; without a global lock the singly-linked
   children lists can corrupt and make lookups/stat/rename hang. */
static spinlock_t ramfs_tree_lock = { 0 };

static inline void ramfs_tree_lock_acquire(unsigned long *flags) {
    acquire_irqsave(&ramfs_tree_lock, flags);
}
static inline void ramfs_tree_lock_release(unsigned long flags) {
    release_irqrestore(&ramfs_tree_lock, flags);
}

/* Syscalls can run with thread_current() still a kernel helper while
 * thread_get_current_user() is the process whose euid must own new files. */
static thread_t *ramfs_cred(void)
{
    thread_t *t = thread_get_current_user();
    if (t)
        return t;
    return thread_current();
}

static int ramfs_capable(thread_t *task, unsigned capability)
{
    if (!task) return 1; /* kernel-originated maintenance */
    if (task->process)
        return process_has_cap(task->process, capability);
    return task->euid == 0;
}

static void ramfs_set_create_owner(struct ramfs_node *n)
{
    thread_t *ct = ramfs_cred();
    if (!n)
        return;
    if (ct) {
        n->uid = ct->euid;
        n->gid = ct->egid;
    }
}

static void ramfs_apply_umask_mode(struct ramfs_node *n, mode_t base_perm)
{
    thread_t *user = thread_get_current_user();
    thread_t *ct;
    unsigned int um;
    mode_t type;
    if (!n || !user)
        return;
    ct = ramfs_cred();
    um = ct ? (ct->umask & 07777u) : 0022u;
    type = n->mode & 0170000u;
    n->mode = type | (base_perm & 07777u & ~(mode_t)um);
}

static int ramfs_in_group(thread_t *ct, gid_t gid)
{
    int i;
    if (!ct)
        return 0;
    if (ct->egid == gid)
        return 1;
    for (i = 0; i < ct->ngroups && i < AXON_NGROUPS_MAX; i++) {
        if (ct->groups[i] == gid)
            return 1;
    }
    return 0;
}

static int ramfs_dir_writable(struct ramfs_node *dir, thread_t *ct)
{
    mode_t m;
    if (!dir)
        return 0;
    if (!ct || ramfs_capable(ct, AXON_CAP_DAC_OVERRIDE))
        return 1;
    m = dir->mode;
    if (ct->euid == dir->uid && (m & 0200))
        return 1;
    if (ramfs_in_group(ct, dir->gid) && (m & 0020))
        return 1;
    if (m & 0002)
        return 1;
    return 0;
}

static int ramfs_may_unlink_node(struct ramfs_node *parent, struct ramfs_node *n, thread_t *ct)
{
    if (!n || !ramfs_dir_writable(parent, ct))
        return 0;
    /* Sticky bit: only file owner, directory owner, or root. */
    if ((parent->mode & 01000) && ct && !ramfs_capable(ct, AXON_CAP_FOWNER) &&
        ct->euid != n->uid && ct->euid != parent->uid)
        return 0;
    return 1;
}

static struct ramfs_node *ramfs_alloc_node(const char *name, int is_dir) {
    if (!name) name = "";
    struct ramfs_node *n = (struct ramfs_node*)kmalloc(sizeof(*n));
    if (!n) return NULL;
    memset(n, 0, sizeof(*n));
    size_t l = strlen(name) + 1;
    n->name = (char*)kmalloc(l);
    if (!n->name) { kfree(n); return NULL; }
    memcpy(n->name, name, l);
    n->is_dir = is_dir;
    n->ino = ramfs_next_inode++;
    n->mode = is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    n->uid = 0;
    n->gid = 0;
    n->nlink = is_dir ? 2u : 1u;
    n->open_count = 0;
    n->size = 0;
    n->generation = 1;
    n->atime = n->mtime = n->ctime = ramfs_now();
    return n;
}

/* create a symlink at path -> target */
int ramfs_symlink(const char *path, const char *target) {
    if (!path || path[0] != '/' || !target) return -1;
    /* find parent */
    size_t path_len = strlen(path);
    char *tmp = (char*)kmalloc(path_len + 1);
    if (!tmp) return -2;
    memcpy(tmp, path, path_len + 1);
    char *slash = strrchr(tmp, '/');
    char *name = NULL;
    const char *parent_path = NULL;
    if (slash == tmp) {
        parent_path = "/";
        name = slash + 1;
    } else {
        *slash = '\0';
        parent_path = tmp;
        name = slash + 1;
    }
    if (!name || !name[0]) { kfree(tmp); return -3; }
    struct ramfs_node *parent = ramfs_lookup(parent_path);
    if (!parent) { kfree(tmp); return -2; }
    if (!parent->is_dir) { kfree(tmp); return -3; }
    if (ramfs_find_child(parent, name)) { kfree(tmp); return -4; }
    struct ramfs_node *n = ramfs_alloc_node(name, 0);
    if (!n) { kfree(tmp); return -5; }
    n->parent = parent;
    n->next = parent->children;
    parent->children = n;
    /* set symlink mode and store target in data */
    n->mode = S_IFLNK | 0777;
    size_t tlen = strlen(target);
    n->data = (char*)kmalloc(tlen + 1);
    if (!n->data) {
        /* rollback */
        if (parent->children == n) parent->children = n->next;
        else {
            struct ramfs_node *p = parent->children;
            while (p && p->next != n) p = p->next;
            if (p && p->next == n) p->next = n->next;
        }
        ramfs_free_node_shallow(n);
        kfree(tmp);
        return -6;
    }
    memcpy(n->data, target, tlen+1);
    n->size = tlen;
    n->capacity = tlen + 1;
    ramfs_set_create_owner(n);
    kfree(tmp);
    return 0;
}

/* Create hard link: newpath will point to same inode as oldpath. */
static int ramfs_link_inode(struct ramfs_node *target, const char *newpath)
{
    size_t new_len;
    char *tmp;
    char *slash;
    const char *parent_path;
    char *name;
    struct ramfs_node *parent;
    struct ramfs_node *link;
    size_t nlen;
    unsigned long irqf = 0;

    if (!target || !newpath || newpath[0] != '/')
        return -1;
    if (target->is_dir)
        return -1;
    if (target->link_target)
        target = target->link_target;

    new_len = strlen(newpath);
    tmp = (char *)kmalloc(new_len + 1);
    if (!tmp)
        return -5;
    memcpy(tmp, newpath, new_len + 1);
    slash = strrchr(tmp, '/');
    parent_path = NULL;
    name = NULL;
    if (slash == tmp) {
        parent_path = "/";
        name = slash + 1;
    } else if (slash) {
        *slash = '\0';
        parent_path = tmp;
        name = slash + 1;
    } else {
        kfree(tmp);
        return -3;
    }
    if (!name || !name[0]) {
        kfree(tmp);
        return -3;
    }

    parent = ramfs_lookup(parent_path);
    if (!parent) {
        kfree(tmp);
        return -2;
    }
    if (!parent->is_dir) {
        kfree(tmp);
        return -3;
    }

    link = (struct ramfs_node *)kmalloc(sizeof(*link));
    if (!link) {
        kfree(tmp);
        return -5;
    }
    memset(link, 0, sizeof(*link));
    nlen = strlen(name) + 1;
    link->name = (char *)kmalloc(nlen);
    if (!link->name) {
        kfree(link);
        kfree(tmp);
        return -5;
    }
    memcpy(link->name, name, nlen);
    link->link_target = target;
    ramfs_tree_lock_acquire(&irqf);
    if (ramfs_find_child(parent, name)) {
        ramfs_tree_lock_release(irqf);
        kfree(link->name);
        kfree(link);
        kfree(tmp);
        return -17;
    }
    link->parent = parent;
    link->next = parent->children;
    parent->children = link;
    target->nlink++;
    ramfs_tree_lock_release(irqf);
    kfree(tmp);
    return 0;
}

int ramfs_link(const char *oldpath, const char *newpath) {
    struct ramfs_node *target;

    if (!oldpath || oldpath[0] != '/' || !newpath || newpath[0] != '/')
        return -1;
    target = ramfs_lookup(oldpath);
    if (!target)
        return -2;
    return ramfs_link_inode(target, newpath);
}

int ramfs_link_open_file(struct fs_file *file, const char *newpath)
{
    struct ramfs_file_handle *fh;
    struct ramfs_node *target;
    char normalized[512];

    if (!file || !newpath || newpath[0] != '/')
        return -1;
    if (fs_resolve_parent_path(newpath, normalized, sizeof(normalized)) != 0)
        return -1;
    newpath = normalized;
    /* ramfs/tmpfs only — overlay wraps a different driver_private. */
    if (file->fs_private != ramfs_root || !file->driver_private)
        return -1;
    if (file->type != FS_TYPE_REG)
        return -1;
    fh = (struct ramfs_file_handle *)file->driver_private;
    target = fh->node;
    if (!target)
        return -2;
    if (target->is_memfd)
        return -EXDEV;
    return ramfs_link_inode(target, newpath);
}

static struct ramfs_node *ramfs_resolve_link(struct ramfs_node *n) {
    return (n && n->link_target) ? n->link_target : n;
}

static void ramfs_file_set_backing(struct fs_file *f, struct ramfs_node *n)
{
    if (!f || !n)
        return;
    f->backing_id = PAGECACHE_ID_RAMFS(n->ino);
    f->backing_gen = n->generation;
}

struct fs_file *ramfs_create_memfd(const char *name)
{
    struct ramfs_node *n;
    struct ramfs_file_handle *fh;
    struct fs_file *f;
    char *path;
    size_t len;

    if (!name || !ramfs_root)
        return NULL;
    len = strlen(name);
    n = ramfs_alloc_node(name, 0);
    if (!n)
        return NULL;
    f = (struct fs_file *)kmalloc(sizeof(*f));
    fh = (struct ramfs_file_handle *)kmalloc(sizeof(*fh));
    path = (char *)kmalloc(len + sizeof("/memfd: (deleted)"));
    if (!f || !fh || !path) {
        if (path) kfree(path);
        if (fh) kfree(fh);
        if (f) kfree(f);
        ramfs_free_node_shallow(n);
        return NULL;
    }
    snprintf(path, len + sizeof("/memfd: (deleted)"), "/memfd:%s (deleted)", name);
    memset(f, 0, sizeof(*f));
    ramfs_set_create_owner(n);
    n->mode = S_IFREG | 0777;
    n->nlink = 0;
    n->open_count = 1;
    n->is_memfd = 1;
    fh->node = n;
    f->path = path;
    f->fs_private = ramfs_driver.driver_data;
    f->driver_private = fh;
    f->type = FS_TYPE_REG;
    f->inode_kind_known = 1;
    f->refcount = 1;
    f->flags = 2; /* O_RDWR */
    f->is_memfd = 1;
    ramfs_file_set_backing(f, n);
    return f;
}

/*
 * Live generation for page-cache lookups.  backing_gen is snapshotted at
 * open(); after a write(2)/ftruncate bumps the inode generation the cache
 * entries are re-stamped, and a stale-handle lookup would MISS and re-read
 * the file (zeros for a posix_fallocate'd MAP_SHARED file) instead of the
 * live frame.  Report the node's current generation so MAP_SHARED faults
 * always resolve to the coherent cached frame.
 */
static uint64_t ramfs_current_generation(struct fs_file *file)
{
    if (!file || !file->driver_private)
        return file ? file->backing_gen : 0;
    struct ramfs_file_handle *fh = (struct ramfs_file_handle *)file->driver_private;
    struct ramfs_node *n = fh->node;
    if (!n)
        return file->backing_gen;
    unsigned long irqf;
    unsigned long long g;
    acquire_irqsave(&n->io_lock, &irqf);
    g = (unsigned long long)n->generation;
    release_irqrestore(&n->io_lock, irqf);
    return (uint64_t)g;
}

static void ramfs_inode_changed(struct ramfs_node *n)
{
    if (!n)
        return;
    n->mtime = n->ctime = ramfs_now();
    n->generation++;
    if (ramfs_diag_left > 0 && ramfs_diag_pg(NULL, n->name)) {
        ramfs_diag_left--;
        klogprintf_logonly("pc[FSCHG] ino=%lu name=%s gen=%llu\n",
                (unsigned long)n->ino, n->name ? n->name : "?",
                (unsigned long long)n->generation);
    }
    pagecache_invalidate(PAGECACHE_ID_RAMFS(n->ino), n->generation);
}

static int ramfs_chunk_alloc_data(struct ramfs_data_chunk *chunk)
{
    int rc = ramfs_charge_page();
    if (rc)
        return rc;
#if defined(AXON_EXPERIMENTAL_DIRECT_MAP) && AXON_EXPERIMENTAL_DIRECT_MAP
    /* Experimental only: preserve the PA/VA/generation handle so freeing
     * never passes a high direct-map pointer to the identity-mapped PMM. */
    if (ramfs_high_page_alloc(&chunk->high_page) == 0) {
        chunk->data = chunk->high_page.va;
        chunk->from_pmm = 2;
    }
#endif
    if (!chunk->data && pmm_ready()) {
        chunk->data = (char *)pmm_alloc_page();
        if (chunk->data)
            chunk->from_pmm = 1;
    }
    /* The object heap is reserved separately from PMM. If the page pool is
     * exhausted, its remaining space is still usable, and vice versa. */
    if (!chunk->data) {
        chunk->data = (char *)kmalloc(RAMFS_DATA_CHUNK_SIZE);
        chunk->from_pmm = 0;
    }
    if (!chunk->data) {
        ramfs_uncharge_page();
        return -ENOMEM;
    }
    memset(chunk->data, 0, RAMFS_DATA_CHUNK_SIZE);
    return 0;
}

static void ramfs_chunk_list_free(struct ramfs_data_chunk *chunk)
{
    while (chunk) {
        struct ramfs_data_chunk *next = chunk->next;
        if (chunk->data) {
#if defined(AXON_EXPERIMENTAL_DIRECT_MAP) && AXON_EXPERIMENTAL_DIRECT_MAP
            if (chunk->from_pmm == 2)
                (void)ramfs_high_page_free(chunk->high_page);
            else
#endif
            if (chunk->from_pmm)
                pmm_free_page(chunk->data);
            else
                kfree(chunk->data);
            ramfs_uncharge_page();
        }
        kfree(chunk);
        chunk = next;
    }
}

static struct ramfs_data_chunk *ramfs_chunk_find(struct ramfs_node *n, size_t index)
{
    struct ramfs_data_chunk *chunk;
    if (!n)
        return NULL;
    chunk = (n->chunks_cursor && n->chunks_cursor->index <= index)
            ? n->chunks_cursor : n->chunks;
    for (; chunk; chunk = chunk->next) {
        if (chunk->index == index) {
            n->chunks_cursor = chunk;
            return chunk;
        }
        if (chunk->index > index)
            break;
    }
    return NULL;
}

static struct ramfs_data_chunk *ramfs_chunk_get(struct ramfs_node *n, size_t index,
                                               int *error)
{
    struct ramfs_data_chunk *prev = NULL, *chunk;
    if (n->chunks_tail && index >= n->chunks_tail->index) {
        if (index == n->chunks_tail->index)
            return n->chunks_tail;
        prev = n->chunks_tail;
        chunk = NULL;
    } else {
        for (chunk = n->chunks; chunk && chunk->index < index; chunk = chunk->next)
            prev = chunk;
    }
    if (chunk && chunk->index == index)
        return chunk;

    struct ramfs_data_chunk *created = (struct ramfs_data_chunk *)kmalloc(sizeof(*created));
    if (!created) {
        *error = -ENOMEM;
        return NULL;
    }
    memset(created, 0, sizeof(*created));
    *error = ramfs_chunk_alloc_data(created);
    if (*error) {
        kfree(created);
        return NULL;
    }
    created->index = index;
    if (prev) {
        created->next = prev->next;
        prev->next = created;
    } else {
        created->next = n->chunks;
        n->chunks = created;
    }
    if (!created->next)
        n->chunks_tail = created;
    if (!n->chunks_tail)
        n->chunks_tail = created;
    return created;
}

static ssize_t ramfs_chunked_read_locked(struct ramfs_node *n, void *buf,
                                         size_t size, size_t offset)
{
    size_t copy, pos, done = 0;
    if (!n || !n->chunked || !buf)
        return -EINVAL;
    if (offset >= n->size)
        return 0;
    copy = size;
    if (copy > n->size - offset)
        copy = n->size - offset;
    pos = offset;
    while (done < copy) {
        size_t index = pos / RAMFS_DATA_CHUNK_SIZE;
        size_t in_chunk = pos % RAMFS_DATA_CHUNK_SIZE;
        size_t amount = RAMFS_DATA_CHUNK_SIZE - in_chunk;
        if (amount > copy - done)
            amount = copy - done;
        struct ramfs_data_chunk *chunk = ramfs_chunk_find(n, index);
        if (chunk)
            memcpy((char *)buf + done, chunk->data + in_chunk, amount);
        else
            memset((char *)buf + done, 0, amount);
        pos += amount;
        done += amount;
    }
    return (ssize_t)done;
}

static ssize_t ramfs_chunked_write_locked(struct ramfs_node *n, const void *buf,
                                          size_t size, size_t offset)
{
    size_t done = 0;
    if (!n || !n->chunked || (!buf && size != 0))
        return -EINVAL;
    int error = 0;
    while (done < size) {
        size_t pos = offset + done;
        size_t index = pos / RAMFS_DATA_CHUNK_SIZE;
        size_t in_chunk = pos % RAMFS_DATA_CHUNK_SIZE;
        size_t amount = RAMFS_DATA_CHUNK_SIZE - in_chunk;
        if (amount > size - done)
            amount = size - done;
        struct ramfs_data_chunk *chunk = ramfs_chunk_get(n, index, &error);
        if (!chunk)
            break;
        memcpy(chunk->data + in_chunk, (const char *)buf + done, amount);
        done += amount;
    }
    if (done && offset + done > n->size)
        n->size = offset + done;
    return done ? (ssize_t)done : error;
}

/* Convert a contiguous or initfs-borrowed file to independently allocated
 * pages. File data can use the PMM pool instead of the kernel object heap;
 * holes remain implicit zeroes. */
static int ramfs_chunkify_locked(struct ramfs_node *n)
{
    struct ramfs_data_chunk *head = NULL, *tail = NULL;
    size_t copy_len;
    int error = -ENOMEM;

    if (!n || n->is_dir)
        return -1;
    if (n->chunked)
        return 0;
    copy_len = n->data ? n->capacity : 0;
    if (copy_len > n->size)
        copy_len = n->size;
    for (size_t off = 0; off < copy_len; ) {
        size_t index = off / RAMFS_DATA_CHUNK_SIZE;
        size_t in_chunk = off % RAMFS_DATA_CHUNK_SIZE;
        size_t amount = RAMFS_DATA_CHUNK_SIZE - in_chunk;
        if (amount > copy_len - off)
            amount = copy_len - off;
        struct ramfs_data_chunk *chunk = (struct ramfs_data_chunk *)kmalloc(sizeof(*chunk));
        if (!chunk)
            goto fail;
        memset(chunk, 0, sizeof(*chunk));
        int rc = ramfs_chunk_alloc_data(chunk);
        if (rc) {
            error = rc;
            kfree(chunk);
            goto fail;
        }
        memcpy(chunk->data + in_chunk, n->data + off, amount);
        chunk->index = index;
        if (tail)
            tail->next = chunk;
        else
            head = chunk;
        tail = chunk;
        off += amount;
    }

    if (n->data && !n->data_borrowed && heap_ptr_is_kmalloc(n->data))
        kfree(n->data);
    n->data = NULL;
    n->data_borrowed = 0;
    n->capacity = 0;
    n->chunks = head;
    n->chunks_tail = tail;
    n->chunks_cursor = NULL;
    n->chunked = 1;
    return 0;

fail:
    ramfs_chunk_list_free(head);
    return error;
}

static void ramfs_free_data_owned(struct ramfs_node *n) {
    if (!n)
        return;
    ramfs_chunk_list_free(n->chunks);
    n->chunks = NULL;
    n->chunks_tail = NULL;
    n->chunks_cursor = NULL;
    n->chunked = 0;
    if (n->data && !n->data_borrowed && heap_ptr_is_kmalloc(n->data))
        kfree(n->data);
    n->data = NULL;
    n->data_borrowed = 0;
    n->capacity = 0;
}

static void ramfs_free_xattrs(struct ramfs_node *n) {
    struct ramfs_xattr *x, *next;
    if (!n)
        return;
    for (x = n->xattrs; x; x = next) {
        next = x->next;
        if (x->name)
            kfree(x->name);
        if (x->value)
            kfree(x->value);
        kfree(x);
    }
    n->xattrs = NULL;
}

/* Linux: an unlinked inode stays alive until the last close. */
static void ramfs_maybe_free_inode(struct ramfs_node *n) {
    if (!n || n->is_dir)
        return;
    if (n->nlink > 0 || n->open_count > 0)
        return;
    if (n->parent)
        ramfs_unlink_from_parent(n);
    if (ramfs_diag_left > 0 && ramfs_diag_pg(NULL, n->name)) {
        ramfs_diag_left--;
        klogprintf_logonly("uvm[FREE] pid=%lu ino=%lu name=%s gen=%llu nlink=%d open=%d\n",
                thread_current() ? (unsigned long)thread_current()->linux_tgid : 0UL,
                (unsigned long)n->ino, n->name ? n->name : "?",
                (unsigned long long)n->generation, (int)n->nlink, (int)n->open_count);
    }
    if (n->name) {
        kfree(n->name);
        n->name = NULL;
    }
    pagecache_invalidate(PAGECACHE_ID_RAMFS(n->ino), 0);
    ramfs_free_data_owned(n);
    ramfs_free_xattrs(n);
    kfree(n);
}

static void ramfs_free_node_shallow(struct ramfs_node *n) {
    if (!n) return;
    if (n->name) kfree(n->name);
    ramfs_free_data_owned(n);
    ramfs_free_xattrs(n);
    kfree(n);
}

static int ramfs_materialize_node_locked(struct ramfs_node *n) {
    if (!n || n->is_dir || !n->data_borrowed) return 0;
    if (n->size == 0 || !n->data) {
        n->data = NULL;
        n->data_borrowed = 0;
        n->capacity = 0;
        return 0;
    }
    if (ramfs_limit_pages || n->size > RAMFS_CHUNKIFY_THRESHOLD)
        return ramfs_chunkify_locked(n);
    char *copy = (char *)kmalloc(n->size);
    if (!copy)
        return ramfs_chunkify_locked(n);
    memcpy(copy, n->data, n->size);
    n->data = copy;
    n->data_borrowed = 0;
    n->capacity = n->size;
    return 0;
}

/*
 * Before krealloc/kfree: ensure n->data is a live kmalloc block.
 * Empty initfs borrows used to leave a raw archive pointer with
 * data_borrowed=0 → krealloc(initrd) Oops (repos.conf / vi :w).
 */
static int ramfs_ensure_heap_data_locked(struct ramfs_node *n) {
    if (!n || n->is_dir)
        return 0;
    if (n->chunked)
        return 0;
    if (n->data_borrowed)
        return ramfs_materialize_node_locked(n);
    if (!n->data)
        return 0;
    if (heap_ptr_is_kmalloc(n->data))
        return 0;
    if (n->size == 0) {
        n->data = NULL;
        n->capacity = 0;
        return 0;
    }
    n->data_borrowed = 1;
    return ramfs_materialize_node_locked(n);
}

static struct ramfs_node *ramfs_find_child(struct ramfs_node *parent, const char *name) {
    if (!parent || !parent->children) return NULL;
    struct ramfs_node *c = parent->children;
    /* Guard against list corruption (cycles) — never hang in directory traversal. */
    int guard = 0;
    while (c && guard++ < 65536) {
        if (strcmp(c->name, name) == 0) return c;
        c = c->next;
    }
    return NULL;
}

/* Lookup must take the same lock as create/unlink (Linux d_lookup vs d_lock). */
static struct ramfs_node *ramfs_find_child_sync(struct ramfs_node *parent, const char *name)
{
    unsigned long irqf = 0;
    struct ramfs_node *c;

    ramfs_tree_lock_acquire(&irqf);
    c = ramfs_find_child(parent, name);
    ramfs_tree_lock_release(irqf);
    return c;
}

/* Return pointer to next path component within an absolute path string.
   Advances *p. Copies component into out (NUL-terminated).
   Returns 1 if a component was read, 0 if end reached. */
static int ramfs_next_component(const char **p, char *out, size_t out_cap) {
    if (!p || !*p || !out || out_cap == 0) return 0;
    const char *s = *p;
    while (*s == '/') s++;
    if (*s == '\0') { *p = s; return 0; }
    const char *e = s;
    while (*e && *e != '/') e++;
    size_t len = (size_t)(e - s);
    if (len >= out_cap) len = out_cap - 1;
    memcpy(out, s, len);
    out[len] = '\0';
    *p = e;
    return 1;
}

/* Build absolute path to a node into buf. Returns 0 on success.
   If node is root, returns "/". */
static int ramfs_build_path(struct ramfs_node *node, char *buf, size_t bufsz) {
    if (!buf || bufsz == 0) return -1;
    if (!node) { buf[0] = '\0'; return -1; }
    if (node == ramfs_root) {
        if (bufsz < 2) { buf[0] = '\0'; return -1; }
        buf[0] = '/'; buf[1] = '\0';
        return 0;
    }

    /* collect components from node up to (but excluding) root */
    const char *parts[64];
    int count = 0;
    struct ramfs_node *cur = node;
    while (cur && cur != ramfs_root && count < (int)(sizeof(parts)/sizeof(parts[0]))) {
        parts[count++] = cur->name ? cur->name : "";
        cur = cur->parent;
    }
    if (!cur) { buf[0] = '\0'; return -1; }

    /* write in reverse */
    size_t pos = 0;
    if (pos + 1 >= bufsz) { buf[0] = '\0'; return -1; }
    buf[pos++] = '/';
    for (int i = count - 1; i >= 0; i--) {
        const char *p = parts[i];
        size_t l = p ? strlen(p) : 0;
        if (l == 0) continue;
        if (pos + l + 1 >= bufsz) { buf[0] = '\0'; return -1; }
        memcpy(buf + pos, p, l);
        pos += l;
        if (i != 0) buf[pos++] = '/';
    }
    buf[pos] = '\0';
    /* ensure it is absolute */
    if (buf[0] != '/') return -1;
    return 0;
}

/*
 * Lookup by absolute path for lstat/readlink semantics (Linux):
 * follow every intermediate symlink; do not follow the final component.
 * The old implementation refused intermediate symlinks entirely, so
 * `/var/run/X` failed with ENOENT while getdents on the open(`/var/run`)
 * (followed) directory still listed X — classic ls "cannot access" spam.
 */
/* Callers holding ramfs_tree_lock must not reacquire it for each component. */
static struct ramfs_node *ramfs_lookup_nofollow_impl(const char *path, int tree_locked) {
    if (!path) return NULL;
    if (strcmp(path, "/") == 0) return ramfs_root;
    if (path[0] != '/') return NULL;

    int depth = 0;
    char *curpath = (char *)kmalloc(strlen(path) + 1);
    if (!curpath) return NULL;
    strcpy(curpath, path);

    while (depth < 16) {
        depth++;
        struct ramfs_node *cur = ramfs_root;
        const char *p = curpath;
        char comp[256];
        int restarted = 0;
        while (ramfs_next_component(&p, comp, sizeof(comp)) && cur) {
            if (!cur->is_dir) { kfree(curpath); return NULL; }
            if (strcmp(comp, ".") == 0) continue;
            if (strcmp(comp, "..") == 0) {
                cur = cur->parent ? cur->parent : ramfs_root;
                continue;
            }
            struct ramfs_node *child = tree_locked
                ? ramfs_find_child(cur, comp) : ramfs_find_child_sync(cur, comp);
            if (!child) {
                kfree(curpath);
                return NULL;
            }
            const char *peekp = p;
            char peek[2];
            int has_more = ramfs_next_component(&peekp, peek, sizeof(peek)) ? 1 : 0;

            if ((child->mode & S_IFLNK) == S_IFLNK) {
                if (!has_more) {
                    kfree(curpath);
                    return child; /* final symlink: leave unfollowed */
                }
                while (*p == '/') p++;
                const char *rest = (*p) ? p : NULL;
                /* Include the symlink's parent for relative targets. Otherwise
                 * /usr/bin/sh -> busybox is truncated to /usr/bin/b, and
                 * appending a remaining component can overrun the allocation. */
                char parentbuf[2048] = "";
                if (child->data[0] != '/' &&
                    ramfs_build_path(child->parent ? child->parent : ramfs_root,
                                     parentbuf, sizeof(parentbuf)) != 0) {
                    kfree(curpath);
                    return NULL;
                }
                size_t newlen = strlen(parentbuf) + strlen(child->data) +
                                (rest ? strlen(rest) : 0) + 3;
                char *newpath = (char *)kmalloc(newlen);
                if (!newpath) {
                    kfree(curpath);
                    return NULL;
                }
                if (child->data[0] == '/') {
                    strcpy(newpath, child->data);
                } else {
                    size_t plen = strlen(parentbuf);
                    if (plen > 1 && parentbuf[plen - 1] == '/')
                        parentbuf[plen - 1] = '\0';
                    snprintf(newpath, newlen, "%s/%s", parentbuf, child->data);
                }
                if (rest) {
                    size_t curlen = strlen(newpath);
                    newpath[curlen] = '/';
                    newpath[curlen + 1] = '\0';
                    strncat(newpath, rest, newlen - curlen - 2);
                }
                kfree(curpath);
                curpath = newpath;
                restarted = 1;
                break;
            }
            cur = child;
        }
        if (!restarted) {
            kfree(curpath);
            /*
             * Return the final dentry unchanged. Callers that access inode
             * contents explicitly resolve hard links; unlink/rename/lchown
             * must operate on the named dentry itself.
             */
            return cur;
        }
    }
    kfree(curpath);
    return NULL;
}

static struct ramfs_node *ramfs_lookup_nofollow(const char *path) {
    return ramfs_lookup_nofollow_impl(path, 0);
}

static struct ramfs_node *ramfs_lookup(const char *path) {
    if (!path) return NULL;
    if (strcmp(path, "/") == 0) return ramfs_root;
    if (path[0] != '/') return NULL;
    /* We'll implement basic symlink resolution with limited depth. */
    int depth = 0;
    char *curpath = (char*)kmalloc(strlen(path) + 1);
    if (!curpath) return NULL;
    strcpy(curpath, path);
    while (depth < 16) {
        depth++;
        struct ramfs_node *cur = ramfs_root;
        const char *p = curpath;
        char comp[256];
        int restarted = 0;
        while (ramfs_next_component(&p, comp, sizeof(comp)) && cur) {
            if (!cur->is_dir) { kfree(curpath); return NULL; }
            if (strcmp(comp, ".") == 0) continue;
            if (strcmp(comp, "..") == 0) {
                cur = cur->parent ? cur->parent : ramfs_root;
                continue;
            }
            struct ramfs_node *child = ramfs_find_child_sync(cur, comp);
            if (!child) { kfree(curpath); return NULL; }
            if ((child->mode & S_IFLNK) == S_IFLNK) {
                /* remaining path (skip slashes) */
                while (*p == '/') p++;
                const char *rest = (*p) ? p : NULL;
                char parentbuf[2048] = "";
                if (child->data[0] != '/' &&
                    ramfs_build_path(child->parent ? child->parent : ramfs_root,
                                     parentbuf, sizeof(parentbuf)) != 0) {
                    kfree(curpath);
                    return NULL;
                }
                size_t newlen = strlen(parentbuf) + strlen(child->data) +
                                (rest ? strlen(rest) : 0) + 3;
                char *newpath = (char*)kmalloc(newlen);
                if (!newpath) { kfree(curpath); return NULL; }
                if (child->data[0] == '/') {
                    /* absolute target */
                    strcpy(newpath, child->data);
                } else {
                    /* relative to parent directory of symlink */
                    /* join parent path + relative target */
                    size_t plen = strlen(parentbuf);
                    if (plen > 1 && parentbuf[plen - 1] == '/') parentbuf[plen - 1] = '\0';
                    snprintf(newpath, newlen, "%s/%s", parentbuf, child->data);
                }
                if (rest) {
                    size_t curlen = strlen(newpath);
                    newpath[curlen] = '/';
                    newpath[curlen+1] = '\0';
                    strncat(newpath, rest, newlen - curlen - 2);
                }
                kfree(curpath);
                curpath = newpath;
                /* restart outer loop to resolve new path */
                restarted = 1;
                break;
            }
            /* not a symlink: continue traversal */
            cur = child;
        }
        if (!restarted) {
            /* finished without hitting symlink; resolve hard link if any */
            kfree(curpath);
            return ramfs_resolve_link(cur);
        }
        /* else we restarted due to symlink; continue loop */
        /* loop continues, curpath updated */
    }
    kfree(curpath);
    return NULL;
}

static int ramfs_create(const char *path, struct fs_file **out_file) {
    if (!path || path[0] != '/') return -1;
    /* find parent */
    size_t path_len = strlen(path);
    char *tmp = (char*)kmalloc(path_len + 1);
    if (!tmp) return -2;
    memcpy(tmp, path, path_len + 1);
    char *slash = strrchr(tmp, '/');
    char *name = NULL;
    const char *parent_path = NULL;
    if (slash == tmp) {
        /* parent is root */
        parent_path = "/";
        name = slash + 1;
    } else {
        *slash = '\0';
        parent_path = tmp;
        name = slash + 1;
    }
    if (!name || !name[0]) { kfree(tmp); return -3; }
    struct ramfs_node *parent = ramfs_lookup(parent_path);
    if (!parent) { kfree(tmp); return -2; }
    if (!parent->is_dir) { kfree(tmp); return -3; }
    {
        unsigned long irqf = 0;
        ramfs_tree_lock_acquire(&irqf);
        int exists = (ramfs_find_child(parent, name) != NULL);
        ramfs_tree_lock_release(irqf);
        if (exists) { kfree(tmp); return -4; }
    }
    struct ramfs_node *n = ramfs_alloc_node(name, 0);
    if (!n) { kfree(tmp); return -5; }
    ramfs_set_create_owner(n);
    ramfs_apply_umask_mode(n, 0666);
    {
        unsigned long irqf = 0;
        ramfs_tree_lock_acquire(&irqf);
        n->parent = parent;
        /* insert at head */
        n->next = parent->children;
        parent->children = n;
        ramfs_tree_lock_release(irqf);
    }
    /* create fs_file */
    struct fs_file *f = (struct fs_file*)kmalloc(sizeof(struct fs_file));
    if (!f) {
        /* rollback node insert */
        if (parent->children == n) parent->children = n->next;
        else {
            struct ramfs_node *p = parent->children;
            while (p && p->next != n) p = p->next;
            if (p && p->next == n) p->next = n->next;
        }
        ramfs_free_node_shallow(n);
        kfree(tmp);
        return -6;
    }
    memset(f,0,sizeof(*f));
    size_t plen = strlen(path)+1;
    char *pp = (char*)kmalloc(plen);
    if (!pp) {
        kfree(f);
        /* rollback node insert */
        if (parent->children == n) parent->children = n->next;
        else {
            struct ramfs_node *p = parent->children;
            while (p && p->next != n) p = p->next;
            if (p && p->next == n) p->next = n->next;
        }
        ramfs_free_node_shallow(n);
        kfree(tmp);
        return -6;
    }
    memcpy(pp, path, plen);
    f->path = pp;
    f->size = 0;
    f->fs_private = ramfs_driver.driver_data;
    f->type = n->is_dir ? FS_TYPE_DIR : FS_TYPE_REG;
    f->inode_kind_known = 1;
    f->is_symlink = (n->mode & 0170000u) == 0120000u;
    struct ramfs_file_handle *fh = (struct ramfs_file_handle*)kmalloc(sizeof(*fh));
    if (!fh) {
        kfree(pp);
        kfree(f);
        /* rollback node insert */
        if (parent->children == n) parent->children = n->next;
        else {
            struct ramfs_node *p = parent->children;
            while (p && p->next != n) p = p->next;
            if (p && p->next == n) p->next = n->next;
        }
        ramfs_free_node_shallow(n);
        kfree(tmp);
        return -6;
    }
    fh->node = n;
    n->open_count++;
    f->driver_private = fh;
    ramfs_file_set_backing(f, n);
    if (out_file) *out_file = f;
    kfree(tmp);
    return 0;
}

int ramfs_create_borrowed_file(const char *path, const void *data, size_t size) {
    struct fs_file *f = NULL;
    int rc = ramfs_create(path, &f);
    if (rc != 0) return rc;
    if (!f || !f->driver_private) {
        if (f) ramfs_release(f);
        return -1;
    }
    struct ramfs_file_handle *fh = (struct ramfs_file_handle*)f->driver_private;
    struct ramfs_node *n = fh->node;
    if (!n || n->is_dir) {
        ramfs_release(f);
        return -1;
    }
    unsigned long irqf;
    acquire_irqsave(&n->io_lock, &irqf);
    /*
     * Linux empty regular file: no backing pages. Never keep a raw initrd
     * pointer when size==0 — that left data_borrowed=0 and later krealloc'd
     * the archive address (heap: invalid realloc / fake ramfs OOM).
     */
    if (data && size > 0) {
        n->data = (char *)data;
        n->data_borrowed = 1;
        n->size = size;
        n->capacity = size;
    } else {
        n->data = NULL;
        n->data_borrowed = 0;
        n->size = 0;
        n->capacity = 0;
    }
    f->size = (off_t)n->size;
    release_irqrestore(&n->io_lock, irqf);
    ramfs_inode_changed(n);
    f->backing_gen = n->generation;
    ramfs_release(f);
    return 0;
}

static int ramfs_open(const char *path, struct fs_file **out_file) {
    /* IMPORTANT: do NOT follow symlinks here.
       VFS (`fs_open`) is responsible for resolving symlinks in paths.
       Returning the symlink node allows lstat/readlink to work. */
    struct ramfs_node *n = ramfs_lookup_nofollow(path);
    if (!n) return -1;
    n = ramfs_resolve_link(n); /* hard links: use target for data */
    struct fs_file *f = (struct fs_file*)kmalloc(sizeof(struct fs_file));
    if (!f) return -2;
    memset(f,0,sizeof(*f));
    size_t plen = strlen(path)+1;
    char *pp = (char*)kmalloc(plen);
    if (!pp) { kfree(f); return -2; }
    memcpy(pp, path, plen);
    f->path = pp;
    f->size = n->size;
    f->fs_private = ramfs_driver.driver_data;
    f->type = n->is_dir ? FS_TYPE_DIR : FS_TYPE_REG;
    struct ramfs_file_handle *fh = (struct ramfs_file_handle*)kmalloc(sizeof(*fh));
    if (!fh) { kfree(pp); kfree(f); return -2; }
    fh->node = n;
    n->open_count++;
    f->driver_private = fh;
    ramfs_file_set_backing(f, n);
    if (ramfs_diag_left > 0 && ramfs_diag_pg(path, n->name)) {
        ramfs_diag_left--;
        klogprintf_logonly("uvm[OPEN] pid=%lu ino=%lu size=%llu gen=%llu path=%s\n",
                thread_current() ? (unsigned long)thread_current()->linux_tgid : 0UL,
                (unsigned long)n->ino, (unsigned long long)n->size,
                (unsigned long long)n->generation, path);
    }
    if (out_file) *out_file = f;
    return 0;
}

static ssize_t ramfs_read(struct fs_file *file, void *buf, size_t size, size_t offset) {
    if (!file || !file->driver_private) return -1;
    struct ramfs_file_handle *fh = (struct ramfs_file_handle*)file->driver_private;
    struct ramfs_node *n = fh->node;
    if (n->is_dir) {
        /* produce ext2-like dir entries, respect offset */
        size_t pos = 0;
        size_t written = 0;
        struct ext2_dir_entry de;
        uint8_t *out = (uint8_t*)buf;
        /* Emit "." and ".." first for POSIX/readdir compatibility (ls and getdents expect them) */
        {
            static const char *const dot_entries[] = { ".", ".." };
            for (int di = 0; di < 2; di++) {
                const char *nm = dot_entries[di];
                size_t namelen = strlen(nm);
                size_t rec_len = (size_t)(8 + namelen);
                rec_len = (rec_len + 3) & ~3u;
                if (rec_len < sizeof(struct ext2_dir_entry)) rec_len = sizeof(struct ext2_dir_entry);
                if (pos + rec_len <= (size_t)offset) { pos += rec_len; continue; }
                if (written >= size) break;
                uint8_t tmp[64];
                for (size_t zi = 0; zi < sizeof(tmp); zi++) tmp[zi] = 0;
                de.inode = 1;
                de.rec_len = (uint16_t)rec_len;
                de.name_len = (uint8_t)namelen;
                de.file_type = EXT2_FT_DIR;
                memcpy(tmp, &de, 8);
                memcpy(tmp + 8, nm, namelen);
                size_t entry_off = ((size_t)offset > pos) ? (size_t)offset - pos : 0;
                size_t avail = size - written;
                size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
                if (tocopy > avail) tocopy = avail;
                memcpy(out + written, tmp + entry_off, tocopy);
                written += tocopy;
                pos += rec_len;
            }
        }
        for (struct ramfs_node *c = n->children; c; c = c->next) {
            struct ramfs_node *r = ramfs_resolve_link(c);
            size_t namelen = strlen(c->name);
            /* record length: header (8) + name, padded to 4 bytes for compatibility */
            size_t rec_len = (size_t)(8 + namelen);
            rec_len = (rec_len + 3) & ~3u;
            if (rec_len < sizeof(struct ext2_dir_entry)) rec_len = sizeof(struct ext2_dir_entry);
            if (pos + rec_len <= (size_t)offset) { pos += rec_len; continue; }
            if (written >= size) break;
            uint8_t tmp[512];
            /* initialize buffer to zero to avoid leaking memory beyond name */
            for (size_t zi = 0; zi < sizeof(tmp); zi++) tmp[zi] = 0;
            de.inode = (uint32_t)(r->ino & 0xFFFFFFFFu);
            de.rec_len = (uint16_t)rec_len;
            de.name_len = (uint8_t)namelen;
            de.file_type = ((c->mode & S_IFLNK) == S_IFLNK) ? EXT2_FT_SYMLINK : (r->is_dir ? EXT2_FT_DIR : EXT2_FT_REG_FILE);
            memcpy(tmp, &de, 8);
            memcpy(tmp + 8, c->name, namelen);
            size_t entry_off = 0;
            if (offset > (ssize_t)pos) entry_off = (size_t)offset - pos;
            size_t avail = size - written;
            size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
            if (tocopy > avail) tocopy = avail;
            memcpy(out + written, tmp + entry_off, tocopy);
            written += tocopy;
            pos += rec_len;
        }

        /* Also expose direct child mountpoints (e.g. "/dev" under "/") even when
           there is no ramfs node for them. This fixes cases where mountpoints
           are accessible via path lookup but invisible via `ls`/getdents. */
        if (file->path && file->path[0] == '/') {
            char mnames[8][64];
            int mc = fs_get_mount_children(file->path, mnames, 8);
            for (int mi = 0; mi < mc; mi++) {
                const char *nm = mnames[mi];
                if (!nm || !nm[0]) continue;
                if (strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0) continue;
                /* do not duplicate existing ramfs entries */
                if (ramfs_find_child(n, nm)) continue;

                size_t namelen = strlen(nm);
                size_t rec_len = (size_t)(8 + namelen);
                rec_len = (rec_len + 3) & ~3u;
                if (rec_len < sizeof(struct ext2_dir_entry)) rec_len = sizeof(struct ext2_dir_entry);
                if (pos + rec_len <= (size_t)offset) { pos += rec_len; continue; }
                if (written >= size) break;

                uint8_t tmp[128];
                for (size_t zi = 0; zi < sizeof(tmp); zi++) tmp[zi] = 0;
                de.inode = 1;
                de.rec_len = (uint16_t)rec_len;
                de.name_len = (uint8_t)namelen;
                de.file_type = EXT2_FT_DIR;
                memcpy(tmp, &de, 8);
                memcpy(tmp + 8, nm, namelen);

                size_t entry_off = 0;
                if (offset > (ssize_t)pos) entry_off = (size_t)offset - pos;
                size_t avail = size - written;
                size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
                if (tocopy > avail) tocopy = avail;
                memcpy(out + written, tmp + entry_off, tocopy);
                written += tocopy;
                pos += rec_len;
            }
        }
        return (ssize_t)written;
    } else {
        unsigned long irqf;
        acquire_irqsave(&n->io_lock, &irqf);
        if (offset >= n->size) {
            release_irqrestore(&n->io_lock, irqf);
            return 0;
        }
        size_t copy = size;
        if (offset + copy > n->size) copy = n->size - offset;
        if (n->chunked) {
            ssize_t result = ramfs_chunked_read_locked(n, buf, size, offset);
            release_irqrestore(&n->io_lock, irqf);
            return result;
        }
        /* Sparse grow (posix_fallocate): i_size can exceed the kmalloc payload. */
        if (!n->data || offset >= n->capacity) {
            memset(buf, 0, copy);
        } else {
            size_t have = n->capacity - offset;
            if (have >= copy) {
                memcpy(buf, n->data + offset, copy);
            } else {
                memcpy(buf, n->data + offset, have);
                memset((char *)buf + have, 0, copy - have);
            }
        }
        release_irqrestore(&n->io_lock, irqf);
        return (ssize_t)copy;
    }
}

int ramfs_chmod(const char *path, mode_t mode) {
    if (!path) return -1;
    struct ramfs_node *n = ramfs_lookup(path);
    if (!n) return -1;
    /* permission: only owner or root */
    thread_t* ct = ramfs_cred();
    uid_t uid = ct ? ct->euid : 0;
    if (ct && (unsigned)uid != n->uid && !ramfs_capable(ct, AXON_CAP_FOWNER)) return -1;
    /* chmod changes permission/special bits, never the inode file type. */
    n->mode = (n->mode & 0170000u) | (mode & 07777u);
    return 0;
}

int ramfs_fchmod_file(struct fs_file *file, mode_t mode) {
    if (!file || file->fs_private != ramfs_driver.driver_data || !file->driver_private)
        return -1;
    struct ramfs_file_handle *h = (struct ramfs_file_handle *)file->driver_private;
    struct ramfs_node *n = h->node;
    if (!n) return -1;
    thread_t *ct = ramfs_cred();
    if (ct && (unsigned)ct->euid != n->uid && !ramfs_capable(ct, AXON_CAP_FOWNER)) return -1;
    unsigned long flags;
    ramfs_tree_lock_acquire(&flags);
    n->mode = (n->mode & 0170000u) | (mode & 07777u);
    ramfs_tree_lock_release(flags);
    return 0;
}

int ramfs_chown(const char *path, uid_t uid, gid_t gid) {
    if (!path) return -1;
    struct ramfs_node *n = ramfs_lookup(path);
    if (!n) return -1;
    thread_t *ct = ramfs_cred();
    if (ct && !ramfs_capable(ct, AXON_CAP_CHOWN)) return -1;
    /* Linux chown(2): (uid_t)-1 / (gid_t)-1 means leave unchanged. */
    if (uid != (uid_t)-1) n->uid = uid;
    if (gid != (gid_t)-1) n->gid = gid;
    /* Clear set-id bits when ownership changes. */
    n->mode &= ~(mode_t)06000;
    return 0;
}

int ramfs_lchown(const char *path, uid_t uid, gid_t gid) {
    if (!path) return -1;
    /* lchown(2) operates on the final symlink dentry itself. */
    struct ramfs_node *n = ramfs_lookup_nofollow(path);
    if (!n) return -1;
    thread_t *ct = ramfs_cred();
    if (ct && !ramfs_capable(ct, AXON_CAP_CHOWN)) return -1;
    if (uid != (uid_t)-1) n->uid = uid;
    if (gid != (gid_t)-1) n->gid = gid;
    n->mode &= ~(mode_t)06000;
    return 0;
}

int ramfs_ftruncate(struct fs_file *file, off_t length) {
    if (!file || !file->driver_private) return -22; /* EINVAL */
    if (length < 0) return -22;
    struct ramfs_file_handle *fh = (struct ramfs_file_handle *)file->driver_private;
    struct ramfs_node *n = fh->node;
    if (!n || n->is_dir) return -22;
    thread_t *ct = ramfs_cred();
    if (ct && (unsigned)ct->euid != n->uid && !ramfs_capable(ct, AXON_CAP_FOWNER)) return -22;
    size_t newsize = (size_t)length;
    if ((off_t)newsize != length) return -22; /* overflow */

    if (ramfs_diag_left > 0 && ramfs_diag_pg(file->path, n->name)) {
        ramfs_diag_left--;
        klogprintf_logonly("uvm[TRUNC] pid=%lu ino=%lu old=%llu new=%llu gen=%llu path=%s\n",
                thread_current() ? (unsigned long)thread_current()->linux_tgid : 0UL,
                (unsigned long)n->ino, (unsigned long long)n->size,
                (unsigned long long)newsize, (unsigned long long)n->generation,
                file->path ? file->path : "?");
    }

    acquire(&n->io_lock);
    if (newsize == n->size) {
        release(&n->io_lock);
        return 0;
    }
    if (newsize == 0) {
        ramfs_free_data_owned(n);
        n->size = 0;
        file->size = 0;
        pagecache_zero_from(PAGECACHE_ID_RAMFS(n->ino), 0);
        ramfs_inode_changed(n);
        file->backing_gen = n->generation;
        release(&n->io_lock);
        return 0;
    }
    if (newsize < n->size) {
        /* Materializing borrowed data can itself convert it to pages.
         * Decide how to truncate only after that conversion. */
        int rc = n->chunked ? 0 : ramfs_ensure_heap_data_locked(n);
        if (rc) {
            release(&n->io_lock);
            return rc;
        }
        if (n->chunked) {
            size_t keep_index = newsize / RAMFS_DATA_CHUNK_SIZE;
            size_t keep_bytes = newsize % RAMFS_DATA_CHUNK_SIZE;
            struct ramfs_data_chunk **link = &n->chunks;
            n->chunks_cursor = NULL;
            n->chunks_tail = NULL;
            while (*link) {
                struct ramfs_data_chunk *chunk = *link;
                int discard = chunk->index > keep_index ||
                        (chunk->index == keep_index && keep_bytes == 0);
                if (discard) {
                    *link = chunk->next;
                    chunk->next = NULL;
                    ramfs_chunk_list_free(chunk);
                    continue;
                }
                if (chunk->index == keep_index && keep_bytes > 0)
                    memset(chunk->data + keep_bytes, 0,
                           RAMFS_DATA_CHUNK_SIZE - keep_bytes);
                n->chunks_tail = chunk;
                link = &chunk->next;
            }
            n->size = newsize;
            file->size = (off_t)n->size;
            pagecache_zero_from(PAGECACHE_ID_RAMFS(n->ino), newsize);
            ramfs_inode_changed(n);
            file->backing_gen = n->generation;
            release(&n->io_lock);
            return 0;
        }
        char *d = (char *)krealloc(n->data, newsize);
        if (!d) {
            release(&n->io_lock);
            return -12; /* ENOMEM */
        }
        n->data = d;
        n->size = newsize;
        n->capacity = newsize;
        file->size = (off_t)n->size;
        pagecache_zero_from(PAGECACHE_ID_RAMFS(n->ino), newsize);
        ramfs_inode_changed(n);
        file->backing_gen = n->generation;
        release(&n->io_lock);
        return 0;
    }
    /* Grow: Linux tmpfs fallocate raises i_size and leaves holes. Page cache
     * zeros on fault; MAP_SHARED attaches stay coherent (no generation bump). */
    pagecache_zero_from(PAGECACHE_ID_RAMFS(n->ino), n->size);
    n->size = newsize;
    file->size = (off_t)n->size;
    n->mtime = n->ctime = ramfs_now();
    release(&n->io_lock);
    return 0;
}

int ramfs_fill_stat(struct fs_file *file, struct stat *st) {
    if (!file || !st || !file->driver_private) return -1;
    struct ramfs_file_handle *fh = (struct ramfs_file_handle*)file->driver_private;
    if (!fh || !fh->node) return -1;
    struct ramfs_node *n = fh->node;
    unsigned long irqf;
    int locked = (!n->is_dir);
    if (locked)
        acquire_irqsave(&n->io_lock, &irqf);
    st->st_ino = (ino_t)n->ino;
    /* Use stored node mode (supports S_IFLNK, S_IFREG, S_IFDIR) */
    st->st_mode = (mode_t)n->mode;
    st->st_nlink = (nlink_t)n->nlink;
    st->st_uid = n->uid;
    st->st_gid = n->gid;
    st->st_size = (off_t)n->size;
    st->st_atime = n->atime;
    st->st_mtime = n->mtime;
    st->st_ctime = n->ctime;
    if (locked)
        release_irqrestore(&n->io_lock, irqf);
    return 0;
}

static ssize_t ramfs_write(struct fs_file *file, const void *buf, size_t size, size_t offset) {
    if (!file || !file->driver_private) return -1;
    if (!buf && size != 0) return -EFAULT;
    struct ramfs_file_handle *fh = (struct ramfs_file_handle*)file->driver_private;
    struct ramfs_node *n = fh->node;
    if (!n) return -1;
    if (n->is_dir) return -EISDIR;
    if (size == 0) return 0;
    if (size > (size_t)-1 - offset) return -EINVAL;
    /* Linux: write(2) on an already-open fd does not re-check ownership.
     * Re-checking euid here turned apt sandbox / fork+exec writes into EIO. */
    /*
     * ramfs is never touched from interrupt context. Keeping IF=0 while
     * krealloc copies a multi-megabyte archive stalls timers, networking and
     * every runnable userspace task. The scheduler does not preempt ring 0, so
     * an ordinary spinlock still serializes this transaction safely.
     */
    acquire(&n->io_lock);
    size_t write_end = offset + size;
    int rc = ramfs_limit_pages ? ramfs_chunkify_locked(n) :
             ramfs_ensure_heap_data_locked(n);
    if (rc) {
        release(&n->io_lock);
        return rc;
    }
    if (n->chunked || write_end > RAMFS_CHUNKIFY_THRESHOLD) {
        rc = ramfs_chunkify_locked(n);
        if (rc) {
            release(&n->io_lock);
            return rc;
        }
        ssize_t result = ramfs_chunked_write_locked(n, buf, size, offset);
        if (result > 0) {
            file->size = (off_t)n->size;
            ramfs_inode_changed(n);
            file->backing_gen = n->generation;
        }
        release(&n->io_lock);
        return result;
    }
    /* Geometric capacity avoids O(file_size^2) copying during archive extract. */
    const size_t CHUNK = 64 * 1024; /* 64 KiB */
    size_t write_pos = offset;
    size_t src_pos = 0;
    size_t remaining = size;
    while (remaining > 0) {
        size_t chunk = remaining > CHUNK ? CHUNK : remaining;
        size_t needed_end = write_pos + chunk;
        if (needed_end < write_pos) {
            release(&n->io_lock);
            return -1;
        }
        if (needed_end > n->capacity) {
            size_t capacity = n->capacity ? n->capacity : 4096u;
            while (capacity < needed_end) {
                size_t next = capacity + capacity / 2u;
                if (next <= capacity) {
                    capacity = needed_end;
                    break;
                }
                capacity = next;
            }
            char *d;
            size_t old_cap = n->capacity;
            if (!n->data) {
                d = (char*)kmalloc(capacity);
                if (d) memset(d, 0, capacity);
            } else {
                d = (char*)krealloc(n->data, capacity);
                if (d && capacity > old_cap)
                    memset(d + old_cap, 0, capacity - old_cap);
            }
            if (!d && capacity > needed_end) {
                capacity = needed_end;
                if (!n->data) {
                    d = (char*)kmalloc(capacity);
                    if (d) memset(d, 0, capacity);
                } else {
                    d = (char*)krealloc(n->data, capacity);
                    if (d && capacity > old_cap)
                        memset(d + old_cap, 0, capacity - old_cap);
                }
            }
            if (!d) {
                /* A fragmented heap may have plenty of free memory but no
                 * contiguous block large enough even below the normal chunking
                 * threshold. Preserve the existing data and finish this write
                 * using small chunks instead of failing archive extraction. */
                if (ramfs_chunkify_locked(n) == 0) {
                    ssize_t part = ramfs_chunked_write_locked(
                        n, (const char *)buf + src_pos, remaining, write_pos);
                    if (part > 0)
                        src_pos += (size_t)part;
                    if (src_pos) {
                        file->size = (off_t)n->size;
                        ramfs_inode_changed(n);
                        file->backing_gen = n->generation;
                    }
                    release(&n->io_lock);
                    return src_pos ? (ssize_t)src_pos : part;
                }
                kprintf("ramfs OOM: write alloc failed path=%s needed=%llu heap_used=%llu heap_total=%llu\n",
                    file && file->path ? file->path : "(null)", (unsigned long long)needed_end,
                    (unsigned long long)heap_used_bytes(), (unsigned long long)heap_total_bytes());
                /* kprintf only: never klogprintf here — klog may hold klog_lock during fs_write (deadlock). */
                kprintf("ramfs: write: alloc failed path=%s needed_end=%u\n",
                        file && file->path ? file->path : "(null)", (unsigned)needed_end);
                if (src_pos) {
                    file->size = (off_t)n->size;
                    ramfs_inode_changed(n);
                    file->backing_gen = n->generation;
                }
                release(&n->io_lock);
                return src_pos ? (ssize_t)src_pos : -ENOMEM;
            }
            n->data = d;
            n->capacity = capacity;
        }
        if (needed_end > n->size) {
            if (n->data && n->size < n->capacity) {
                size_t zfrom = n->size;
                size_t zto = needed_end < n->capacity ? needed_end : n->capacity;
                if (zto > zfrom)
                    memset(n->data + zfrom, 0, zto - zfrom);
            }
            n->size = needed_end;
        }
        memcpy(n->data + write_pos, (const char*)buf + src_pos, chunk);
        write_pos += chunk;
        src_pos += chunk;
        remaining -= chunk;
    }
    /* Never shrink n->size here: a short write at the start/middle must not truncate the tail.
     * (klog and others append using offset = f->size; a bug or race that reused a stale offset
     * previously chopped the file and left krealloc gaps full of garbage.) */
    file->size = (off_t)n->size; /* keep handle in sync for stat/read */
    ramfs_inode_changed(n);
    file->backing_gen = n->generation;
    release(&n->io_lock);
    return (ssize_t)size;
}

static void ramfs_release(struct fs_file *file) {
    if (!file) return;
    if (file->driver_private) {
        struct ramfs_file_handle *fh = (struct ramfs_file_handle *)file->driver_private;
        if (fh->node) {
            if (fh->node->open_count > 0)
                fh->node->open_count--;
            ramfs_maybe_free_inode(fh->node);
        }
        kfree(fh);
    }
    if (file->path) kfree((void*)file->path);
    kfree(file);
}

int ramfs_mkdir(const char *path) {
    if (!path) return -1;
    /* create directory node */
    if (path[0] != '/') return -1;
    size_t path_len = strlen(path);
    char *tmp = (char*)kmalloc(path_len + 2);
    if (!tmp) return -2;
    memcpy(tmp, path, path_len + 1);
    /* ensure no trailing slash */
    size_t l = strlen(tmp);
    if (l > 1 && tmp[l-1] == '/') tmp[l-1] = '\0';
    /* find parent */
    char *slash = strrchr(tmp, '/');
    const char *parent_path = NULL;
    char *name;
    if (slash == tmp) { parent_path = "/"; name = slash + 1; }
    else { *slash = '\0'; parent_path = tmp; name = slash + 1; }
    if (!name || !name[0]) { kfree(tmp); return -3; }
    struct ramfs_node *parent = ramfs_lookup(parent_path);
    if (!parent) { kfree(tmp); return -2; }
    if (!parent->is_dir) { kfree(tmp); return -3; }
    if (ramfs_find_child(parent, name)) { kfree(tmp); return -4; }
    struct ramfs_node *n = ramfs_alloc_node(name, 1);
    if (!n) { kfree(tmp); return -5; }
    ramfs_set_create_owner(n);
    ramfs_apply_umask_mode(n, 0777);
    n->parent = parent;
    n->next = parent->children;
    parent->children = n;
    kfree(tmp);
    return 0;
}

/* Unlink node from its parent's children list without freeing the node. */
static void ramfs_unlink_from_parent(struct ramfs_node *n) {
    if (!n || !n->parent) return;
    unsigned long irqf = 0;
    ramfs_tree_lock_acquire(&irqf);
    struct ramfs_node **pp = &n->parent->children;
    /* Guard against list corruption (cycles). */
    int guard = 0;
    while (*pp && guard++ < 65536) {
        if (*pp == n) {
            *pp = n->next;
            n->next = NULL;
            n->parent = NULL;
            break;
        }
        pp = &(*pp)->next;
    }
    ramfs_tree_lock_release(irqf);
}

/* rename(oldpath, newpath) - move/overwrite. Same fs only. */
int ramfs_rename(const char *oldpath, const char *newpath) {
    if (!oldpath || oldpath[0] != '/' || !newpath || newpath[0] != '/') return -1;
    if (strcmp(oldpath, newpath) == 0) return 0;
    int dbg = 0;
    struct ramfs_node *old_node = ramfs_lookup_nofollow(oldpath);
    if (!old_node) return -2; /* ENOENT */

    /* parse newpath into parent + basename */
    size_t new_len = strlen(newpath);
    char *tmp = (char *)kmalloc(new_len + 1);
    if (!tmp) return -5;
    memcpy(tmp, newpath, new_len + 1);
    char *slash = strrchr(tmp, '/');
    const char *new_parent_path = NULL;
    char *new_name = NULL;
    if (slash == tmp) { new_parent_path = "/"; new_name = slash + 1; }
    else if (slash) { *slash = '\0'; new_parent_path = tmp; new_name = slash + 1; }
    else { kfree(tmp); return -3; }
    if (!new_name || !new_name[0]) { kfree(tmp); return -3; }

    struct ramfs_node *new_parent = ramfs_lookup(new_parent_path);
    if (!new_parent) { kfree(tmp); return -2; }
    if (!new_parent->is_dir) { kfree(tmp); return -3; }

    struct ramfs_node *existing = ramfs_find_child(new_parent, new_name);
    if (existing && existing != old_node) {
        /* overwrite: remove existing (root only in ramfs_remove) */
        int rr = ramfs_remove(newpath);
        if (rr != 0) { kfree(tmp); return rr; }
    }

    ramfs_unlink_from_parent(old_node);
    if (old_node->name) kfree(old_node->name);
    size_t nlen = strlen(new_name) + 1;
    old_node->name = (char *)kmalloc(nlen);
    if (!old_node->name) { kfree(tmp); return -5; }
    memcpy(old_node->name, new_name, nlen);
    {
        unsigned long irqf = 0;
        ramfs_tree_lock_acquire(&irqf);
        old_node->parent = new_parent;
        old_node->next = new_parent->children;
        new_parent->children = old_node;
        ramfs_tree_lock_release(irqf);
    }
    kfree(tmp);
    return 0;
}

int ramfs_remove(const char *path) {
    if (!path) return -1;
    if (strcmp(path, "/") == 0) return -2;
    /*
     * Boot/kernel context has no creds — treat that as privileged (otherwise
     * fs_unlink of initfs NSS stubs silently fails). Userspace follows Linux
     * unlink: write on the parent, plus sticky-bit owner checks.
     */
    thread_t* ct = ramfs_cred();
    /* unlink(2): do not follow the final symlink; operate on the dentry. */
    struct ramfs_node *n = ramfs_lookup_nofollow(path);
    if (!n) return -3;
    struct ramfs_node *p = n->parent;
    if (!p) return -4;
    if (ct && !ramfs_may_unlink_node(p, n, ct)) return -1;

    /* Hard-link dentry: drop the name, keep the inode until nlink==0. */
    if (n->link_target) {
        struct ramfs_node *target = n->link_target;
        ramfs_unlink_from_parent(n);
        if (n->name) kfree(n->name);
        kfree(n);
        if (target->nlink > 0)
            target->nlink--;
        if (target->nlink == 0)
            ramfs_maybe_free_inode(target);
        return 0;
    }

    ramfs_unlink_from_parent(n);
    if (n->nlink > 0)
        n->nlink--;
    /* Still named via hard-link dentries — leave orphan inode alive. */
    if (!n->is_dir) {
        ramfs_maybe_free_inode(n);
        return 0;
    }

    /* free recursively */
    struct ramfs_node *stack[64]; int sp = 0;
    stack[sp++] = n;
    while (sp) {
        struct ramfs_node *cur = stack[--sp];
        /* Guard against list corruption (cycles) in children/sibling lists. */
        int guard = 0;
        for (struct ramfs_node *c = cur->children; c && guard++ < 65536; c = c->next) {
            if (sp < 64) stack[sp++] = c;
        }
        if (cur->name) kfree(cur->name);
        if (!cur->is_dir && !cur->link_target)
            pagecache_invalidate(PAGECACHE_ID_RAMFS(cur->ino), 0);
        ramfs_free_data_owned(cur);
        ramfs_free_xattrs(cur);
        kfree(cur);
    }
    return 0;
}

#define RAMFS_WHITEOUT_UID 0xffffu

static struct ramfs_xattr *ramfs_xattr_find(struct ramfs_node *inode, const char *name) {
    struct ramfs_xattr *x;
    for (x = inode->xattrs; x; x = x->next) {
        if (x->name && strcmp(x->name, name) == 0)
            return x;
    }
    return NULL;
}

ssize_t ramfs_getxattr(const char *path, const char *name, void *value, size_t size) {
    struct ramfs_node *n, *inode;
    struct ramfs_xattr *x;
    unsigned long flags;
    ssize_t ret;
    if (!path || !name)
        return -EINVAL;
    ramfs_tree_lock_acquire(&flags);
    n = ramfs_lookup_nofollow_impl(path, 1);
    if (!n) {
        ramfs_tree_lock_release(flags);
        return -ENOENT;
    }
    inode = ramfs_resolve_link(n);
    x = ramfs_xattr_find(inode, name);
    if (!x) {
        ramfs_tree_lock_release(flags);
        return -ENODATA;
    }
    if (size == 0) {
        ret = (ssize_t)x->size;
        ramfs_tree_lock_release(flags);
        return ret;
    }
    if (size < x->size) {
        ramfs_tree_lock_release(flags);
        return -ERANGE;
    }
    if (x->size && value)
        memcpy(value, x->value, x->size);
    ret = (ssize_t)x->size;
    ramfs_tree_lock_release(flags);
    return ret;
}

ssize_t ramfs_listxattr(const char *path, char *list, size_t size) {
    struct ramfs_node *n, *inode;
    struct ramfs_xattr *x;
    unsigned long flags;
    size_t need = 0;
    if (!path)
        return -EINVAL;
    ramfs_tree_lock_acquire(&flags);
    n = ramfs_lookup_nofollow_impl(path, 1);
    if (!n) {
        ramfs_tree_lock_release(flags);
        return -ENOENT;
    }
    inode = ramfs_resolve_link(n);
    for (x = inode->xattrs; x; x = x->next) {
        if (!x->name)
            continue;
        need += strlen(x->name) + 1;
    }
    if (need > XATTR_LIST_MAX) {
        ramfs_tree_lock_release(flags);
        return -E2BIG;
    }
    if (size == 0) {
        ramfs_tree_lock_release(flags);
        return (ssize_t)need;
    }
    if (size < need) {
        ramfs_tree_lock_release(flags);
        return -ERANGE;
    }
    if (need && list) {
        size_t off = 0;
        for (x = inode->xattrs; x; x = x->next) {
            size_t nl;
            if (!x->name)
                continue;
            nl = strlen(x->name) + 1;
            memcpy(list + off, x->name, nl);
            off += nl;
        }
    }
    ramfs_tree_lock_release(flags);
    return (ssize_t)need;
}

int ramfs_setxattr(const char *path, const char *name, const void *value, size_t size, int flags) {
    struct ramfs_node *n, *inode;
    struct ramfs_xattr *x;
    unsigned long irqf;
    char *nname = NULL;
    void *nval = NULL;
    size_t nlen;
    if (!path || !name)
        return -EINVAL;
    if (size > XATTR_SIZE_MAX)
        return -E2BIG;
    if (value == NULL && size != 0)
        return -EINVAL;
    nlen = strlen(name);
    if (nlen == 0 || nlen > XATTR_NAME_MAX)
        return -EINVAL;

    ramfs_tree_lock_acquire(&irqf);
    n = ramfs_lookup_nofollow_impl(path, 1);
    if (!n) {
        ramfs_tree_lock_release(irqf);
        return -ENOENT;
    }
    inode = ramfs_resolve_link(n);
    x = ramfs_xattr_find(inode, name);
    if (x) {
        if (flags & XATTR_CREATE) {
            ramfs_tree_lock_release(irqf);
            return -EEXIST;
        }
    } else {
        if (flags & XATTR_REPLACE) {
            ramfs_tree_lock_release(irqf);
            return -ENODATA;
        }
    }

    if (size) {
        nval = kmalloc(size);
        if (!nval) {
            ramfs_tree_lock_release(irqf);
            return -ENOMEM;
        }
        memcpy(nval, value, size);
    }
    if (!x) {
        nname = (char *)kmalloc(nlen + 1);
        if (!nname) {
            if (nval)
                kfree(nval);
            ramfs_tree_lock_release(irqf);
            return -ENOMEM;
        }
        memcpy(nname, name, nlen + 1);
        x = (struct ramfs_xattr *)kmalloc(sizeof(*x));
        if (!x) {
            kfree(nname);
            if (nval)
                kfree(nval);
            ramfs_tree_lock_release(irqf);
            return -ENOMEM;
        }
        memset(x, 0, sizeof(*x));
        x->name = nname;
        x->next = inode->xattrs;
        inode->xattrs = x;
    } else {
        if (x->value)
            kfree(x->value);
    }
    x->value = nval;
    x->size = size;
    inode->ctime = 0; /* wall-clock optional; keep field touched */
    ramfs_tree_lock_release(irqf);
    return 0;
}

int ramfs_removexattr(const char *path, const char *name) {
    struct ramfs_node *n, *inode;
    struct ramfs_xattr *x, **pp;
    unsigned long flags;
    if (!path || !name)
        return -EINVAL;
    ramfs_tree_lock_acquire(&flags);
    n = ramfs_lookup_nofollow_impl(path, 1);
    if (!n) {
        ramfs_tree_lock_release(flags);
        return -ENOENT;
    }
    inode = ramfs_resolve_link(n);
    pp = &inode->xattrs;
    for (x = inode->xattrs; x; pp = &x->next, x = x->next) {
        if (x->name && strcmp(x->name, name) == 0) {
            *pp = x->next;
            if (x->name)
                kfree(x->name);
            if (x->value)
                kfree(x->value);
            kfree(x);
            ramfs_tree_lock_release(flags);
            return 0;
        }
    }
    ramfs_tree_lock_release(flags);
    return -ENODATA;
}

int ramfs_make_whiteout(const char *path) {
    struct fs_file *file = NULL;
    if (!path || path[0] != '/')
        return -1;
    (void)ramfs_remove(path);
    if (ramfs_create(path, &file) != 0 || !file || !file->driver_private) {
        if (file)
            ramfs_release(file);
        return -1;
    }
    struct ramfs_file_handle *handle =
        (struct ramfs_file_handle *)file->driver_private;
    struct ramfs_node *node = handle->node;
    node->mode = S_IFCHR;
    node->uid = RAMFS_WHITEOUT_UID;
    node->gid = 0;
    node->size = 0;
    ramfs_free_data_owned(node);
    ramfs_release(file);
    return 0;
}

int ramfs_path_is_whiteout(const char *path) {
    struct ramfs_node *node = path ? ramfs_lookup_nofollow(path) : NULL;
    return node && (node->mode & 0170000) == S_IFCHR &&
           node->uid == RAMFS_WHITEOUT_UID;
}

struct fs_driver *ramfs_get_driver(void) {
    return &ramfs_driver;
}

/* Linux tmpfs/ramfs mount: same leaf store as root ramfs, distinct fstype name
 * so /proc/mounts and OpenRC mountinfo treat /run as tmpfs — not detmpfs. */
static struct fs_driver tmpfs_driver;
static struct fs_driver_ops tmpfs_ops;
static int tmpfs_ready = 0;
static uint32_t tmpfs_private_seq;

int tmpfs_mount(const char *path) {
    if (!path || path[0] != '/') {
        kprintf("tmpfs_mount: bad path\n");
        return -1;
    }
    if (!ramfs_root) {
        kprintf("tmpfs_mount: ramfs_root NULL path=%s\n", path);
        return -1;
    }
    /* Exact mountpoint: longest-prefix would see overlay on "/" as covering /run. */
    {
        struct fs_driver *md = fs_get_mount_driver_exact(path);
        if (md == &tmpfs_driver)
            return 0;
        /* A direct autofs trigger is intentionally covered by the daemon's
         * real mount. The lower layer remains in the namespace mount stack. */
        if (md && (!md->ops || !md->ops->name ||
                   strcmp(md->ops->name, "autofs") != 0)) {
            const char *n = (md->ops && md->ops->name) ? md->ops->name : "?";
            kprintf("tmpfs_mount: EBUSY path=%s have=%s\n", path, n);
            return -1;
        }
    }
    if (!tmpfs_ready) {
        tmpfs_ops = ramfs_ops;
        tmpfs_ops.name = "tmpfs";
        tmpfs_driver.ops = &tmpfs_ops;
        tmpfs_driver.driver_data = (void *)ramfs_root;
        if (fs_register_driver(&tmpfs_driver) != 0) {
            kprintf("tmpfs_mount: fs_register_driver failed path=%s\n", path);
            return -1;
        }
        tmpfs_ready = 1;
    }
    (void)ramfs_mkdir(path);
    thread_t *current = thread_get_current_user();
    if (!current) current = thread_current();
    uint32_t current_mnt_ns = ns_inum(current ? current->process : NULL, NS_TYPE_MNT);
    uint32_t initial_mnt_ns = ns_inum(NULL, NS_TYPE_MNT);
    if (current_mnt_ns && current_mnt_ns != initial_mnt_ns) {
        struct stat target_stat;
        uint32_t serial = ++tmpfs_private_seq;
        if (!serial) serial = ++tmpfs_private_seq;
        if (vfs_stat(path, &target_stat) != 0 ||
            (target_stat.st_mode & 0170000u) != S_IFDIR)
            return -1;
        return fs_mount_private_tmpfs(path, current_mnt_ns, serial,
                                      target_stat.st_mode);
    }
    if (fs_mount(path, &tmpfs_driver) != 0) {
        kprintf("tmpfs_mount: fs_mount failed path=%s mounts=%d\n",
                path, fs_mount_count());
        return -1;
    }
    return 0;
}

/* RAM-backed files have no device cache to flush. Their contents remain
 * volatile across reboot regardless of the result of fsync. */
static int ramfs_sync(struct fs_file *file) {
    if (!file || !file->driver_private)
        return -9; /* EBADF */
    return 0;
}

int ramfs_register(void) {
    /* init root */
    ramfs_root = ramfs_alloc_node("", 1);
    if (!ramfs_root) return -1;
    ramfs_root->parent = NULL;
    /* Create /dev immediately so it is always in root; critical for ls / visibility */
    (void)ramfs_mkdir("/dev");
    ramfs_driver.ops = &ramfs_ops;
    ramfs_driver.driver_data = (void*)ramfs_root;
    ramfs_ops.name = "ramfs";
    ramfs_ops.create = ramfs_create;
    ramfs_ops.open = ramfs_open;
    ramfs_ops.read = ramfs_read;
    ramfs_ops.write = ramfs_write;
    ramfs_ops.mkdir = ramfs_mkdir;
    ramfs_ops.chmod = ramfs_chmod;
    ramfs_ops.link = ramfs_link;
    ramfs_ops.rename = ramfs_rename;
    ramfs_ops.unlink = ramfs_remove;
    ramfs_ops.release = ramfs_release;
    ramfs_ops.current_generation = ramfs_current_generation;
    ramfs_ops.sync = ramfs_sync;

    return fs_register_driver(&ramfs_driver) == 0
        ? fs_mount("/", &ramfs_driver)
        : -1;
}

int ramfs_unregister(void) {
    return fs_unregister_driver(&ramfs_driver);
}
