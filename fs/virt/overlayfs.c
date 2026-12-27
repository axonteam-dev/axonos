/*
 * Minimal overlayfs for boot root: upper=ramfs, lower=squashfs.
 * Linux live-CD style — squashfs stays mapped; writes go to ramfs (copy-up).
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <heap.h>
#include <fs.h>
#include <stat.h>
#include <ext2.h>
#include <ramfs.h>
#include <squashfs.h>
#include <overlayfs.h>
#include <xattr.h>
#include <klog.h>
#include <vga.h>

#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef EOPNOTSUPP
#define EOPNOTSUPP 95
#endif
#ifndef ENODATA
#define ENODATA 61
#endif
#ifndef EINVAL
#define EINVAL 22
#endif

enum {
    OV_LAYER_UPPER = 1,
    OV_LAYER_LOWER = 2,
    OV_LAYER_MERGED_DIR = 3,
};

struct overlay_file_handle {
    int layer;
    struct fs_file *inner;
    uint8_t *dir_blob;
    size_t dir_blob_len;
};

static struct fs_driver overlay_driver;
static struct fs_driver_ops overlay_ops;
static int overlay_active = 0;
static char g_ov_upperdir[256];
static void overlay_release(struct fs_file *file);

static int ov_map_upper(const char *path, char *out, size_t cap)
{
    if (!path || !out || cap < 2)
        return -1;
    if (g_ov_upperdir[0] == 0) {
        if (strlen(path) >= cap)
            return -1;
        strcpy(out, path);
        return 0;
    }
    if (strcmp(path, "/") == 0) {
        if (strlen(g_ov_upperdir) >= cap)
            return -1;
        strcpy(out, g_ov_upperdir);
        return 0;
    }
    if (snprintf(out, cap, "%s%s", g_ov_upperdir, path) >= (int)cap)
        return -1;
    return 0;
}

static struct fs_driver *ov_upper(void)
{
    if (g_ov_upperdir[0]) {
        struct fs_driver *d = fs_get_mount_driver_exact(g_ov_upperdir);
        if (d && d->ops && d->ops->name &&
            strcmp(d->ops->name, "overlay") != 0 &&
            strcmp(d->ops->name, "overlayfs") != 0 &&
            strcmp(d->ops->name, "squashfs") != 0)
            return d;
        return ramfs_get_driver();
    }
    return ramfs_get_driver();
}

int overlayfs_has_builtin_upper(void)
{
    return g_ov_upperdir[0] == '\0';
}

static int ov_upper_open(const char *path, struct fs_file **out)
{
    struct fs_driver *u = ov_upper();
    char mapped[512];
    if (!u || !u->ops || !u->ops->open)
        return -1;
    if (ov_map_upper(path, mapped, sizeof(mapped)) != 0)
        return -1;
    return u->ops->open(mapped, out);
}

static int ov_upper_remove(const char *path)
{
    struct fs_driver *u = ov_upper();
    char mapped[512];
    if (ov_map_upper(path, mapped, sizeof(mapped)) != 0)
        return -1;
    if (g_ov_upperdir[0] == 0)
        return ramfs_remove(path);
    if (u && u->ops && u->ops->unlink)
        return u->ops->unlink(mapped);
    return -1;
}

static int ov_upper_create(const char *path, struct fs_file **out)
{
    struct fs_driver *u = ov_upper();
    char mapped[512];
    if (!u || !u->ops || !u->ops->create)
        return -1;
    if (ov_map_upper(path, mapped, sizeof(mapped)) != 0)
        return -1;
    return u->ops->create(mapped, out);
}

static int ov_upper_mkdir(const char *path)
{
    struct fs_driver *u = ov_upper();
    char mapped[512];
    if (ov_map_upper(path, mapped, sizeof(mapped)) != 0)
        return -1;
    if (g_ov_upperdir[0] == 0)
        return ramfs_mkdir(path);
    if (!u || !u->ops || !u->ops->mkdir)
        return fs_mkdir(mapped);
    return u->ops->mkdir(mapped);
}

static void ov_release_inner(struct fs_file *inner)
{
    struct fs_driver *drv;
    if (!inner)
        return;
    drv = ramfs_get_driver();
    if (drv && inner->fs_private == drv->driver_data && drv->ops && drv->ops->release) {
        drv->ops->release(inner);
        return;
    }
    if (squashfs_get_driver() && inner->fs_private == squashfs_get_driver()->driver_data) {
        squashfs_release_file(inner);
        return;
    }
    drv = ov_upper();
    if (drv && inner->fs_private == drv->driver_data && drv->ops && drv->ops->release) {
        drv->ops->release(inner);
        return;
    }
    fs_file_free(inner);
}

static int ov_is_upper_file(struct fs_file *inner)
{
    struct fs_driver *lo = squashfs_get_driver();
    if (!inner)
        return 0;
    if (lo && inner->fs_private == lo->driver_data)
        return 0;
    return 1;
}

/* Only the built-in RAM upper has a known no-op sync. An explicitly
 * configured upper may be persistent and must not report false durability. */
static int overlay_sync(struct fs_file *file)
{
    struct overlay_file_handle *handle;
    struct fs_driver *ramfs = ramfs_get_driver();

    if (!file || !file->driver_private)
        return -EINVAL;
    if (!ramfs || ov_upper() != ramfs)
        return -EOPNOTSUPP;

    handle = (struct overlay_file_handle *)file->driver_private;
    if (handle->layer == OV_LAYER_MERGED_DIR)
        return 0;
    if (!handle->inner)
        return -EINVAL;
    if (handle->layer == OV_LAYER_LOWER)
        return 0; /* The squashfs lower layer is immutable. */
    if (handle->layer != OV_LAYER_UPPER ||
        handle->inner->fs_private != ramfs->driver_data)
        return -EOPNOTSUPP;
    return fs_sync_file(handle->inner);
}

/* True if path is a directory on squashfs lower (merged view without upper). */
static int ov_lower_is_dir(const char *path)
{
    struct fs_file *lo = NULL;
    struct stat st;
    if (!path || squashfs_open_path(path, &lo) != 0)
        return 0;
    int ok = (squashfs_fill_stat(lo, &st) == 0) &&
             ((st.st_mode & S_IFDIR) == S_IFDIR);
    ov_release_inner(lo);
    return ok;
}

/*
 * Ensure every parent of `path` exists as a directory in the ramfs upper.
 * Squashfs-only dirs (e.g. /mnt from the image) are materialized into upper so
 * mkdir /mnt/c works — Linux overlay copy-up of the parent directory.
 */
static int ov_ensure_parent_upper(const char *path)
{
    char tmp[512];
    size_t len;
    char *slash;
    struct fs_file *chk = NULL;

    if (!path || path[0] != '/')
        return -1;
    len = strlen(path);
    if (len >= sizeof(tmp))
        return -1;
    memcpy(tmp, path, len + 1);
    slash = strrchr(tmp, '/');
    if (!slash)
        return -1;
    if (slash == tmp)
        return 0; /* parent is "/" */
    *slash = '\0';

    if (ov_upper_open(tmp, &chk) == 0) {
        int ok = (chk->type == FS_TYPE_DIR);
        ov_release_inner(chk);
        if (ok)
            return 0;
        /* Upper object shadows a lower directory (stale copy-up/whiteout). */
        kprintf("overlay: parentfix drop upper non-dir path=%s lower_dir=%d\n", tmp, ov_lower_is_dir(tmp));
        if (ov_lower_is_dir(tmp) && ov_upper_remove(tmp) == 0) {
            /* Re-materialize the directory so children can be created under it. */
            if (ov_upper_mkdir(tmp) == 0)
                return 0;
        }
        return -1;
    }

    /* Recurse first so /a/b materializes /a before /a/b. */
    if (ov_ensure_parent_upper(tmp) != 0) {
        kprintf("overlay: parentfail recurse path=%s\n", path);
        return -1;
    }

    /* Materialize lower-only directory into upper (no whiteout). */
    if (ramfs_path_is_whiteout(tmp) && g_ov_upperdir[0] == 0) {
        kprintf("overlay: parentfail whiteout path=%s\n", path);
        return -1;
    }
    if (ov_upper_mkdir(tmp) == 0)
        return 0;
    kprintf("overlay: parentfail mkdir %s (upperdir=%s)\n", path, g_ov_upperdir[0] ? g_ov_upperdir : "ramfs");
    /* EEXIST / race: confirm upper dir now. */
    if (ov_upper_open(tmp, &chk) == 0) {
        int ok = (chk->type == FS_TYPE_DIR);
        ov_release_inner(chk);
        if (ok)
            return 0;
        kprintf("overlay: parentfail notdir path=%s\n", path);
        return -1;
    }
    /* Parent missing on upper but present on lower — create empty upper dir. */
    if (ov_lower_is_dir(tmp) && ov_upper_mkdir(tmp) == 0)
        return 0;
    kprintf("overlay: parentfail lowonly path=%s lower=%d\n", path, ov_lower_is_dir(tmp));
    return -1;
}

/*
 * O_TRUNC / ftruncate(0): create an empty upper (Linux overlay copy-up for
 * truncate-to-zero). Do NOT full-copy lower then discard — that kmallocs a
 * squashfs block and on failure leaves an orphan empty upper that permanently
 * shadows the good lower file.
 */
static int ov_copy_up_empty(const char *path)
{
    struct fs_file *up = NULL;
    if (!path)
        return -1;
    if (ramfs_path_is_whiteout(path)) {
        if (ramfs_remove(path) != 0)
            return -1;
    }
    if (ov_upper_open(path, &up) == 0) {
        int ok = (up->type == FS_TYPE_REG);
        ov_release_inner(up);
        return ok ? 0 : -1;
    }
    if (ov_ensure_parent_upper(path) != 0)
        return -1;
    if (ov_upper_create(path, &up) != 0)
        return -1;
    ov_release_inner(up);
    /* Match lower mode so sourced scripts stay readable/executable. */
    {
        struct fs_file *lo = NULL;
        struct stat st;
        if (squashfs_open_path(path, &lo) == 0) {
            if (squashfs_fill_stat(lo, &st) == 0)
                (void)ramfs_chmod(path, st.st_mode);
            ov_release_inner(lo);
        }
    }
    return 0;
}

static int ov_copy_up(const char *path)
{
    struct fs_file *lower = NULL;
    struct fs_file *upper = NULL;
    struct stat st;
    uint8_t *buf = NULL;
    size_t sz, off = 0;
    int error = -1;
    const size_t CHUNK = 64 * 1024;

    if (!path)
        return -1;
    if (ramfs_path_is_whiteout(path))
        return -1;
    if (ov_upper_open(path, &upper) == 0) {
        int ok = (upper->type == FS_TYPE_REG || upper->type == FS_TYPE_DIR);
        ov_release_inner(upper);
        return ok ? 0 : -1;
    }
    if (squashfs_open_path(path, &lower) != 0)
        return -1;
    if (squashfs_fill_stat(lower, &st) != 0) {
        ov_release_inner(lower);
        return -1;
    }
    if ((st.st_mode & S_IFLNK) == S_IFLNK) {
        char target[512];
        ssize_t n = squashfs_read_file(lower, target, sizeof(target) - 1, 0);
        ov_release_inner(lower);
        if (n < 0)
            return -1;
        target[n] = '\0';
        if (ov_ensure_parent_upper(path) != 0)
            return -1;
        return ramfs_symlink(path, target) == 0 ? 0 : -1;
    }
    if ((st.st_mode & S_IFDIR) == S_IFDIR) {
        ov_release_inner(lower);
        if (ov_ensure_parent_upper(path) != 0)
            return -1;
        return ov_upper_mkdir(path) == 0 ? 0 : -1;
    }
    sz = (size_t)st.st_size;
    if (ov_ensure_parent_upper(path) != 0) {
        ov_release_inner(lower);
        return -1;
    }
    if (ov_upper_create(path, &upper) != 0) {
        ov_release_inner(lower);
        return -1;
    }
    if (sz > 0) {
        buf = (uint8_t *)kmalloc(CHUNK);
        if (!buf)
            goto copy_fail;
        while (off < sz) {
            size_t want = sz - off;
            ssize_t nr, nw;
            if (want > CHUNK)
                want = CHUNK;
            nr = squashfs_read_file(lower, buf, want, off);
            if (nr <= 0)
                goto copy_fail;
            nw = ov_upper()->ops->write(upper, buf, (size_t)nr, off);
            if (nw <= 0) {
                if (nw < 0)
                    error = (int)nw;
                goto copy_fail;
            }
            off += (size_t)nw;
        }
        kfree(buf);
        buf = NULL;
    }
    ov_release_inner(lower);
    ov_release_inner(upper);
    (void)ramfs_chmod(path, st.st_mode);
    return 0;
copy_fail:
    /* Never leave an orphan upper that shadows a good squashfs lower. */
    kfree(buf);
    ov_release_inner(lower);
    ov_release_inner(upper);
    (void)ramfs_remove(path);
    return error;
}

static int ov_name_in_blob(const uint8_t *blob, size_t len, const char *name)
{
    size_t off = 0;
    size_t nlen = strlen(name);
    while (off + 8 <= len) {
        const struct ext2_dir_entry *de = (const struct ext2_dir_entry *)(blob + off);
        if (de->rec_len < 8)
            break;
        if (off + de->rec_len > len)
            break;
        if (de->name_len == nlen && memcmp(blob + off + 8, name, nlen) == 0)
            return 1;
        off += de->rec_len;
    }
    return 0;
}

static int ov_append_dirent(uint8_t **blob, size_t *len, size_t *cap,
                            const char *name, uint8_t ftype, uint32_t ino)
{
    size_t namelen = strlen(name);
    size_t rec = (8 + namelen + 3) & ~3u;
    struct ext2_dir_entry de;
    if (*len + rec > *cap) {
        size_t ncap = *cap ? *cap * 2 : 512;
        uint8_t *n;
        while (ncap < *len + rec)
            ncap *= 2;
        n = (uint8_t *)kmalloc(ncap);
        if (!n)
            return -1;
        if (*blob)
            memcpy(n, *blob, *len);
        kfree(*blob);
        *blob = n;
        *cap = ncap;
    }
    memset(*blob + *len, 0, rec);
    /* Zero asks getdents to obtain the full 64-bit overlay inode via stat. */
    de.inode = ino;
    de.rec_len = (uint16_t)rec;
    de.name_len = (uint8_t)namelen;
    de.file_type = ftype;
    memcpy(*blob + *len, &de, 8);
    memcpy(*blob + *len + 8, name, namelen);
    *len += rec;
    return 0;
}

static int ov_merge_readdir(const char *path, uint8_t **out_blob, size_t *out_len)
{
    struct fs_file *up = NULL;
    struct fs_file *lo = NULL;
    uint8_t *blob = NULL;
    size_t len = 0, cap = 0;
    uint8_t tmp[512];
    size_t pos;
    char mnames[8][64];
    int mc, mi;

    *out_blob = NULL;
    *out_len = 0;

    (void)ov_append_dirent(&blob, &len, &cap, ".", EXT2_FT_DIR, 0);
    (void)ov_append_dirent(&blob, &len, &cap, "..", EXT2_FT_DIR, 0);

    if (ov_upper_open(path, &up) == 0 && up->type == FS_TYPE_DIR) {
        int steps = 0;
        pos = 0;
        for (;;) {
            ssize_t nr = ov_upper()->ops->read(up, tmp, sizeof(tmp), pos);
            size_t off = 0;
            if (nr <= 0)
                break;
            if (++steps > 4096)
                break;
            while (off + 8 <= (size_t)nr) {
                struct ext2_dir_entry *de = (struct ext2_dir_entry *)(tmp + off);
                char name[256];
                char full[512];
                size_t nlen;
                if (de->rec_len < 8)
                    break;
                if (off + de->rec_len > (size_t)nr)
                    break;
                nlen = de->name_len < sizeof(name) - 1 ? de->name_len : sizeof(name) - 1;
                memcpy(name, tmp + off + 8, nlen);
                name[nlen] = '\0';
                if (strcmp(name, ".") && strcmp(name, "..")) {
                    if (strcmp(path, "/") == 0)
                        snprintf(full, sizeof(full), "/%s", name);
                    else
                        snprintf(full, sizeof(full), "%s/%s", path, name);
                    if (!ramfs_path_is_whiteout(full) && !ov_name_in_blob(blob, len, name))
                        /* Upper inode has a 64-bit overlay tag, which does not
                         * fit this internal 32-bit dirent representation. */
                        (void)ov_append_dirent(&blob, &len, &cap, name, de->file_type, 0);
                }
                off += de->rec_len;
            }
            if (off == 0)
                break;
            pos += off;
            if ((size_t)nr < sizeof(tmp))
                break;
        }
        ov_release_inner(up);
    }

    if (squashfs_open_path(path, &lo) == 0 && lo->type == FS_TYPE_DIR) {
        int steps = 0;
        pos = 0;
        for (;;) {
            ssize_t nr = squashfs_read_file(lo, tmp, sizeof(tmp), pos);
            size_t off = 0;
            if (nr <= 0)
                break;
            if (++steps > 4096)
                break;
            while (off + 8 <= (size_t)nr) {
                struct ext2_dir_entry *de = (struct ext2_dir_entry *)(tmp + off);
                char name[256];
                char full[512];
                size_t nlen;
                if (de->rec_len < 8)
                    break;
                if (off + de->rec_len > (size_t)nr)
                    break;
                nlen = de->name_len < sizeof(name) - 1 ? de->name_len : sizeof(name) - 1;
                memcpy(name, tmp + off + 8, nlen);
                name[nlen] = '\0';
                if (strcmp(name, ".") && strcmp(name, "..")) {
                    if (strcmp(path, "/") == 0)
                        snprintf(full, sizeof(full), "/%s", name);
                    else
                        snprintf(full, sizeof(full), "%s/%s", path, name);
                    if (!ramfs_path_is_whiteout(full) && !ov_name_in_blob(blob, len, name))
                        (void)ov_append_dirent(&blob, &len, &cap, name, de->file_type, de->inode);
                }
                off += de->rec_len;
            }
            if (off == 0)
                break;
            pos += off;
            if ((size_t)nr < sizeof(tmp))
                break;
        }
        ov_release_inner(lo);
    }

    mc = fs_get_mount_children(path, mnames, 8);
    for (mi = 0; mi < mc; mi++) {
        if (mnames[mi][0] && !ov_name_in_blob(blob, len, mnames[mi]))
            (void)ov_append_dirent(&blob, &len, &cap, mnames[mi], EXT2_FT_DIR, 1);
    }

    *out_blob = blob;
    *out_len = len;
    return 0;
}

static struct fs_file *ov_wrap(const char *path, struct fs_file *inner, int layer)
{
    struct fs_file *f;
    struct overlay_file_handle *fh;
    size_t plen;
    char *pp;

    f = (struct fs_file *)kmalloc(sizeof(*f));
    if (!f)
        return NULL;
    memset(f, 0, sizeof(*f));
    plen = strlen(path) + 1;
    pp = (char *)kmalloc(plen);
    if (!pp) {
        kfree(f);
        return NULL;
    }
    memcpy(pp, path, plen);
    fh = (struct overlay_file_handle *)kmalloc(sizeof(*fh));
    if (!fh) {
        kfree(pp);
        kfree(f);
        return NULL;
    }
    memset(fh, 0, sizeof(*fh));
    fh->layer = layer;
    fh->inner = inner;
    f->path = pp;
    f->size = inner ? inner->size : 0;
    f->type = inner ? inner->type : FS_TYPE_DIR;
    f->fs_private = (void *)&overlay_driver;
    f->driver_private = fh;
    if (inner) {
        f->backing_id = inner->backing_id;
        f->backing_gen = inner->backing_gen;
        f->inode_kind_known = inner->inode_kind_known;
        f->is_symlink = inner->is_symlink;
    }
    return f;
}

static int overlay_open(const char *path, struct fs_file **out_file)
{
    struct fs_file *up = NULL;
    struct fs_file *lo = NULL;
    struct fs_file *f;
    struct overlay_file_handle *fh;
    int upper_dir = 0, lower_dir = 0;
    size_t plen;
    char *pp;

    if (!overlay_active || !path || path[0] != '/' || !out_file)
        return -1;
    if (ramfs_path_is_whiteout(path))
        return -2;

    if (ov_upper_open(path, &up) == 0) {
        if (up->type == FS_TYPE_DIR) {
            upper_dir = 1;
        } else {
            f = ov_wrap(path, up, OV_LAYER_UPPER);
            if (!f) {
                ov_release_inner(up);
                return -4;
            }
            *out_file = f;
            return 0;
        }
    }

    if (squashfs_open_path(path, &lo) == 0) {
        if (lo->type == FS_TYPE_DIR) {
            lower_dir = 1;
        } else if (!upper_dir) {
            f = ov_wrap(path, lo, OV_LAYER_LOWER);
            if (!f) {
                ov_release_inner(lo);
                if (up)
                    ov_release_inner(up);
                return -4;
            }
            if (up)
                ov_release_inner(up);
            *out_file = f;
            return 0;
        }
    }

    if (upper_dir || lower_dir || strcmp(path, "/") == 0) {
        if (up) {
            ov_release_inner(up);
            up = NULL;
        }
        if (lo) {
            ov_release_inner(lo);
            lo = NULL;
        }
        f = (struct fs_file *)kmalloc(sizeof(*f));
        if (!f)
            return -4;
        memset(f, 0, sizeof(*f));
        plen = strlen(path) + 1;
        pp = (char *)kmalloc(plen);
        if (!pp) {
            kfree(f);
            return -4;
        }
        memcpy(pp, path, plen);
        fh = (struct overlay_file_handle *)kmalloc(sizeof(*fh));
        if (!fh) {
            kfree(pp);
            kfree(f);
            return -4;
        }
        memset(fh, 0, sizeof(*fh));
        fh->layer = OV_LAYER_MERGED_DIR;
        /*
         * Linux open/stat of a directory does not enumerate it. Build the
         * merged upper+lower dirent stream lazily on the first getdents/read.
         * Eager merging made every prefix probe in symlink resolution scan
         * whole directories, turning ordinary ENOENT lookups into seconds.
         */
        fh->dir_blob = NULL;
        fh->dir_blob_len = 0;
        f->path = pp;
        f->size = 0;
        f->type = FS_TYPE_DIR;
        f->fs_private = (void *)&overlay_driver;
        f->driver_private = fh;
        *out_file = f;
        return 0;
    }

    if (up)
        ov_release_inner(up);
    if (lo)
        ov_release_inner(lo);
    return -2;
}

static int overlay_create(const char *path, struct fs_file **out_file)
{
    struct fs_file *inner = NULL;
    struct fs_file *f;
    if (!overlay_active || !path)
        return -1;
    /* Linux overlay: creat/open(O_CREAT) after unlink replaces the whiteout. */
    if (ramfs_path_is_whiteout(path)) {
        if (ramfs_remove(path) != 0)
            return -1;
    }
    if (ov_ensure_parent_upper(path) != 0) {
        static int create_parent_warn = 8;
        if (create_parent_warn > 0) {
            create_parent_warn--;
            kprintf("overlay: create parent failed path=%s\n", path);
        }
        return -2;
    }
    if (ov_upper_create(path, &inner) != 0) {
        static int create_upper_warn = 8;
        if (create_upper_warn > 0) {
            create_upper_warn--;
            kprintf("overlay: create upper failed path=%s\n", path);
        }
        return -2;
    }
    f = ov_wrap(path, inner, OV_LAYER_UPPER);
    if (!f) {
        ov_release_inner(inner);
        return -4;
    }
    if (out_file)
        *out_file = f;
    else
        overlay_release(f);
    return 0;
}

static int overlay_mkdir(const char *path)
{
    int r;
    int was_whiteout;
    if (!overlay_active || !path)
        return -1;
    was_whiteout = ramfs_path_is_whiteout(path);
    if (was_whiteout) {
        if (ramfs_remove(path) != 0)
            return -1;
    }
    /* Any existing dentry, including a symlink, makes mkdir fail with EEXIST. */
    {
        struct fs_file *chk = NULL;
        if (ov_upper_open(path, &chk) == 0) {
            ov_release_inner(chk);
            return -4;
        }
        /* A whiteout makes the lower dentry absent from the merged view. */
        if (!was_whiteout && squashfs_open_path(path, &chk) == 0) {
            ov_release_inner(chk);
            return -4;
        }
    }
    if (ov_ensure_parent_upper(path) != 0)
        return -2; /* ENOENT — parent missing in merged view */
    r = ov_upper_mkdir(path);
    if (r == -4)
        return -4; /* EEXIST */
    if (r == -2)
        return -2;
    if (r == -3)
        return -3;
    return r;
}

static ssize_t overlay_read(struct fs_file *file, void *buf, size_t size, size_t offset)
{
    struct overlay_file_handle *fh;
    if (!file || !file->driver_private || !buf)
        return -1;
    fh = (struct overlay_file_handle *)file->driver_private;
    if (fh->layer == OV_LAYER_MERGED_DIR) {
        if (!fh->dir_blob) {
            if (ov_merge_readdir(file->path, &fh->dir_blob,
                                 &fh->dir_blob_len) != 0)
                return -1;
            file->size = (off_t)fh->dir_blob_len;
        }
        if (offset >= fh->dir_blob_len)
            return 0;
        if (offset + size > fh->dir_blob_len)
            size = fh->dir_blob_len - offset;
        memcpy(buf, fh->dir_blob + offset, size);
        return (ssize_t)size;
    }
    if (!fh->inner)
        return -1;
    if (fh->layer == OV_LAYER_UPPER)
        return ov_upper()->ops->read(fh->inner, buf, size, offset);
    return squashfs_read_file(fh->inner, buf, size, offset);
}

static int overlay_promote_for_write(struct fs_file *file)
{
    struct overlay_file_handle *fh;
    struct fs_file *neu = NULL;
    if (!file || !file->path || !file->driver_private)
        return -1;
    fh = (struct overlay_file_handle *)file->driver_private;
    if (fh->layer == OV_LAYER_UPPER)
        return 0;
    if (fh->layer != OV_LAYER_LOWER)
        return -1;
    int rc = ov_copy_up(file->path);
    if (rc)
        return rc;
    if (ov_upper_open(file->path, &neu) != 0)
        return -1;
    ov_release_inner(fh->inner);
    fh->inner = neu;
    fh->layer = OV_LAYER_UPPER;
    file->size = neu->size;
    file->backing_id = neu->backing_id;
    file->backing_gen = neu->backing_gen;
    return 0;
}

static ssize_t overlay_write(struct fs_file *file, const void *buf, size_t size, size_t offset)
{
    struct overlay_file_handle *fh;
    ssize_t nw;
    if (!file || !file->driver_private || !buf)
        return -1;
    fh = (struct overlay_file_handle *)file->driver_private;
    if (fh->layer == OV_LAYER_MERGED_DIR)
        return -1;
    int rc = overlay_promote_for_write(file);
    if (rc) {
        static int promote_warn = 8;
        if (promote_warn > 0) {
            promote_warn--;
            kprintf("overlay: write promote failed path=%s\n",
                    file->path ? file->path : "?");
        }
        return rc;
    }
    fh = (struct overlay_file_handle *)file->driver_private;
    nw = ov_upper()->ops->write(fh->inner, buf, size, offset);
    if (nw >= 0 && fh->inner) {
        file->size = fh->inner->size;
        file->backing_id = fh->inner->backing_id;
        file->backing_gen = fh->inner->backing_gen;
    }
    return nw;
}

static void overlay_release(struct fs_file *file)
{
    struct overlay_file_handle *fh;
    if (!file)
        return;
    fh = (struct overlay_file_handle *)file->driver_private;
    if (fh) {
        if (fh->inner)
            ov_release_inner(fh->inner);
        if (fh->dir_blob)
            kfree(fh->dir_blob);
        kfree(fh);
    }
    if (file->path)
        kfree((void *)file->path);
    kfree(file);
}

static int overlay_chmod(const char *path, mode_t mode)
{
    if (!overlay_active || !path)
        return -1;
    if (ov_copy_up(path) != 0) {
        /* upper-only path */
        if (ov_ensure_parent_upper(path) != 0)
            return -1;
    }
    return ramfs_chmod(path, mode);
}

int overlayfs_chown(const char *path, uid_t uid, gid_t gid)
{
    char normalized[512];
    if (!overlay_active || !path)
        return -1;
    if (fs_resolve_parent_path(path, normalized, sizeof(normalized)) != 0)
        return -1;
    path = normalized;
    if (ov_copy_up(path) != 0) {
        if (ov_ensure_parent_upper(path) != 0)
            return -1;
    }
    return ramfs_chown(path, uid, gid);
}

int overlayfs_lchown(const char *path, uid_t uid, gid_t gid)
{
    char normalized[512];
    if (!overlay_active || !path)
        return -1;
    if (fs_resolve_parent_path(path, normalized, sizeof(normalized)) != 0)
        return -1;
    path = normalized;
    /* Upper symlinks must be handled without following their target. */
    if (ramfs_lchown(path, uid, gid) == 0)
        return 0;
    /* Materialize a lower inode/symlink, then update the upper dentry. */
    if (ov_copy_up(path) != 0)
        return -1;
    return ramfs_lchown(path, uid, gid);
}

static int overlay_link(const char *oldpath, const char *newpath)
{
    if (!overlay_active)
        return -1;
    if (ov_copy_up(oldpath) != 0)
        return -1;
    if (ov_ensure_parent_upper(newpath) != 0)
        return -1;
    /*
     * unlinking a lower-layer backup leaves a whiteout at newpath. Linux
     * link(2) may create a new dentry there after the unlink; the whiteout is
     * an overlay implementation detail and must not surface as EEXIST.
     */
    if (ramfs_path_is_whiteout(newpath) && ramfs_remove(newpath) != 0)
        return -1;
    return ramfs_link(oldpath, newpath);
}

static int overlay_rename(const char *oldpath, const char *newpath)
{
    struct fs_driver *u = ov_upper();
    if (!overlay_active || !u || !u->ops || !u->ops->rename)
        return -1;
    if (ov_copy_up(oldpath) != 0)
        return -1;
    if (ov_ensure_parent_upper(newpath) != 0)
        return -1;
    return u->ops->rename(oldpath, newpath);
}

static int overlay_unlink(const char *path)
{
    struct fs_file *up = NULL;
    struct fs_file *lo = NULL;
    int in_upper = 0, in_lower = 0;

    if (!overlay_active || !path)
        return -1;
    if (ov_upper_open(path, &up) == 0) {
        in_upper = 1;
        ov_release_inner(up);
    }
    if (squashfs_open_path(path, &lo) == 0) {
        in_lower = 1;
        ov_release_inner(lo);
    }
    if (in_upper) {
        if (ramfs_remove(path) != 0)
            return -1;
        if (in_lower)
            return ramfs_make_whiteout(path);
        return 0;
    }
    if (in_lower) {
        if (ov_ensure_parent_upper(path) != 0)
            return -1;
        return ramfs_make_whiteout(path);
    }
    return -1;
}

int overlayfs_symlink(const char *path, const char *target)
{
    char normalized[512];
    if (!overlay_active || !path || !target)
        return -1;
    if (fs_resolve_parent_path(path, normalized, sizeof(normalized)) != 0)
        return -2;
    path = normalized;
    /* symlink(2) never replaces an existing dentry, including one that only
     * exists in the lower layer or is itself a dangling symlink. BusyBox's
     * --install -s relies on EEXIST to keep its own executable intact. */
    if (!ramfs_path_is_whiteout(path)) {
        struct fs_file *existing = NULL;
        if (overlay_open(path, &existing) == 0) {
            overlay_release(existing);
            return -4; /* EEXIST */
        }
    }
    if (ramfs_path_is_whiteout(path)) {
        if (ramfs_remove(path) != 0)
            return -1;
    }
    if (ov_ensure_parent_upper(path) != 0)
        return -2;
    {
        int r = ramfs_symlink(path, target);
        if (r == -4) {
            static int symlink_eexist_warn = 8;
            if (symlink_eexist_warn > 0) {
                symlink_eexist_warn--;
                struct fs_file *up = NULL, *lo = NULL;
                int hu = (ov_upper_open(path, &up) == 0);
                int hl = (squashfs_open_path(path, &lo) == 0);
                kprintf("overlay: symlink EEXIST path=%s hu=%d hl=%d up_type=%d lo_type=%d\n",
                        path, hu, hl, hu ? up->type : -1, hl ? lo->type : -1);
                if (hu) ov_release_inner(up);
                if (hl) ov_release_inner(lo);
            }
        } else if (r != 0) {
            kprintf("overlay: symlink fail path=%s target=%s r=%d\n", path, target, r);
        }
        return r;
    }
}

/*
 * Linux overlay: xattrs live on the layer that owns the inode.
 * Lower (squashfs) has no xattr reader yet → -EOPNOTSUPP.
 * set/remove always copy-up then operate on upper (ramfs).
 */
ssize_t overlayfs_getxattr(const char *path, const char *name, void *value, size_t size)
{
    struct fs_file *up = NULL;
    struct fs_file *lo = NULL;
    if (!overlay_active || !path || !name)
        return -EINVAL;
    if (ramfs_path_is_whiteout(path))
        return -ENOENT;
    if (ov_upper_open(path, &up) == 0) {
        ov_release_inner(up);
        return ramfs_getxattr(path, name, value, size);
    }
    if (squashfs_open_path(path, &lo) == 0) {
        ov_release_inner(lo);
        /* SquashFS may store xattrs on disk; we do not decode them yet. */
        return -EOPNOTSUPP;
    }
    return -ENOENT;
}

ssize_t overlayfs_listxattr(const char *path, char *list, size_t size)
{
    struct fs_file *up = NULL;
    struct fs_file *lo = NULL;
    if (!overlay_active || !path)
        return -EINVAL;
    if (ramfs_path_is_whiteout(path))
        return -ENOENT;
    if (ov_upper_open(path, &up) == 0) {
        ov_release_inner(up);
        return ramfs_listxattr(path, list, size);
    }
    if (squashfs_open_path(path, &lo) == 0) {
        ov_release_inner(lo);
        return -EOPNOTSUPP;
    }
    return -ENOENT;
}

int overlayfs_setxattr(const char *path, const char *name, const void *value, size_t size, int flags)
{
    struct fs_file *up = NULL;
    struct fs_file *lo = NULL;
    if (!overlay_active || !path || !name)
        return -EINVAL;
    if (ramfs_path_is_whiteout(path))
        return -ENOENT;
    if (ov_upper_open(path, &up) == 0) {
        ov_release_inner(up);
        return ramfs_setxattr(path, name, value, size, flags);
    }
    if (squashfs_open_path(path, &lo) != 0)
        return -ENOENT;
    ov_release_inner(lo);
    /* Linux: copy-up the inode, then set xattr on upper. */
    if (ov_copy_up(path) != 0)
        return -ENOENT;
    return ramfs_setxattr(path, name, value, size, flags);
}

int overlayfs_removexattr(const char *path, const char *name)
{
    struct fs_file *up = NULL;
    if (!overlay_active || !path || !name)
        return -EINVAL;
    if (ramfs_path_is_whiteout(path))
        return -ENOENT;
    if (ov_upper_open(path, &up) == 0) {
        ov_release_inner(up);
        return ramfs_removexattr(path, name);
    }
    /* Attr only on lower → unsupported until squashfs xattrs are decoded. */
    {
        struct fs_file *lo = NULL;
        if (squashfs_open_path(path, &lo) == 0) {
            ov_release_inner(lo);
            return -EOPNOTSUPP;
        }
    }
    return -ENOENT;
}

int overlayfs_fill_stat(struct fs_file *file, struct stat *st)
{
    struct overlay_file_handle *fh;
    int rc;
    if (!file || !st || !file->driver_private)
        return -1;
    fh = (struct overlay_file_handle *)file->driver_private;
    if (fh->layer == OV_LAYER_MERGED_DIR) {
        /*
         * overlay_open drops the upper/lower dir inodes and only keeps a
         * merged readdir blob. Linux getattr still uses the upper directory
         * inode when it exists (else lower). Hardcoding uid 0 / mode 0755
         * made initdb see "data directory has wrong ownership".
         */
        struct fs_file *up = NULL;
        struct fs_file *lo = NULL;
        int got = -1;
        int upper = 0;
        memset(st, 0, sizeof(*st));
        if (file->path && ov_upper_open(file->path, &up) == 0) {
            got = vfs_fstat(up, st);
            upper = 1;
            ov_release_inner(up);
        } else if (file->path && squashfs_open_path(file->path, &lo) == 0) {
            got = squashfs_fill_stat(lo, st);
            ov_release_inner(lo);
        }
        if (got != 0) {
            st->st_mode = S_IFDIR | 0755;
            st->st_nlink = 2;
            st->st_size = (off_t)fh->dir_blob_len;
        }
        if (got == 0 && upper)
            st->st_ino |= (ino_t)1ULL << 32;
        st->st_dev = 1;
        return 0;
    }
    if (!fh->inner)
        return -1;
    if (fh->layer == OV_LAYER_UPPER)
        rc = vfs_fstat(fh->inner, st);
    else
        rc = squashfs_fill_stat(fh->inner, st);
    /*
     * Linux overlayfs exposes one filesystem device ID regardless of which
     * backing layer supplied an inode. Leaking squashfs st_dev here prevents
     * findmnt/df from recognizing lower-layer paths as part of the root mount.
     */
    if (rc == 0) {
        if (fh->layer == OV_LAYER_UPPER)
            st->st_ino |= (ino_t)1ULL << 32;
        st->st_dev = 1;
    }
    return rc;
}

int overlayfs_ftruncate(struct fs_file *file, off_t length)
{
    struct overlay_file_handle *fh;
    struct fs_file *neu = NULL;
    if (!file || !file->driver_private)
        return -9;
    fh = (struct overlay_file_handle *)file->driver_private;
    if (fh->layer == OV_LAYER_MERGED_DIR)
        return -95;
    if (fh->layer == OV_LAYER_LOWER) {
        /* Truncate-to-zero: empty upper only (see ov_copy_up_empty). */
        if (length == 0) {
            if (ov_copy_up_empty(file->path) != 0)
                return -30;
        } else if (ov_copy_up(file->path) != 0) {
            return -30;
        }
        if (ov_upper_open(file->path, &neu) != 0)
            return -30;
        ov_release_inner(fh->inner);
        fh->inner = neu;
        fh->layer = OV_LAYER_UPPER;
        file->size = neu->size;
        file->backing_id = neu->backing_id;
        file->backing_gen = neu->backing_gen;
    } else if (fh->layer != OV_LAYER_UPPER) {
        return -30;
    }
    fh = (struct overlay_file_handle *)file->driver_private;
    if (!fh || !fh->inner)
        return -30;
    {
        int trc = vfs_ftruncate(fh->inner, length);
        if (trc == 0) {
            file->size = fh->inner->size;
            file->backing_id = fh->inner->backing_id;
            file->backing_gen = fh->inner->backing_gen;
        }
        return trc;
    }
}

int overlayfs_link_open_file(struct fs_file *file, const char *newpath)
{
    struct overlay_file_handle *fh;
    struct fs_file *inner;
    char mapped[512];
    char normalized[512];

    if (!file || !newpath || newpath[0] != '/')
        return -1;
    if (fs_resolve_parent_path(newpath, normalized, sizeof(normalized)) != 0)
        return -1;
    newpath = normalized;
    if (file->fs_private != (void *)&overlay_driver)
        return -1;
    fh = (struct overlay_file_handle *)file->driver_private;
    if (!fh || !fh->inner)
        return -1;
    inner = fh->inner;
    if (ov_map_upper(newpath, mapped, sizeof(mapped)) != 0)
        return -1;
    return ramfs_link_open_file(inner, mapped);
}

int overlayfs_mount_root(void)
{
    if (!squashfs_is_ready())
        return -1;
    if (!ramfs_get_driver())
        return -1;
    /* Replace ramfs mount at "/" with overlay. */
    (void)fs_unmount("/");
    overlay_active = 1;
    if (fs_mount("/", &overlay_driver) != 0) {
        overlay_active = 0;
        (void)fs_mount("/", ramfs_get_driver());
        return -1;
    }
    klogprintf("overlayfs: root mounted (upper=ramfs, lower=squashfs)\n");
    return 0;
}

int overlayfs_set_upperdir(const char *path)
{
    if (!path || path[0] == 0) {
        g_ov_upperdir[0] = 0;
        klogprintf("overlayfs: upperdir=ramfs\n");
        return 0;
    }
    if (path[0] != '/' || strlen(path) >= sizeof(g_ov_upperdir))
        return -1;
    {
        struct fs_driver *d = fs_get_mount_driver_exact(path);
        if (!d || !d->ops || !d->ops->name)
            return -1;
        if (strcmp(d->ops->name, "overlay") == 0 ||
            strcmp(d->ops->name, "overlayfs") == 0 ||
            strcmp(d->ops->name, "squashfs") == 0 ||
            strcmp(d->ops->name, "iso9660") == 0 ||
            strcmp(d->ops->name, "isofs") == 0)
            return -1;
        if (!d->ops->create || !d->ops->write)
            return -1;
    }
    strncpy(g_ov_upperdir, path, sizeof(g_ov_upperdir) - 1);
    g_ov_upperdir[sizeof(g_ov_upperdir) - 1] = 0;
    {
        size_t n = strlen(g_ov_upperdir);
        while (n > 1 && g_ov_upperdir[n - 1] == '/')
            g_ov_upperdir[--n] = 0;
    }
    klogprintf("overlayfs: upperdir=%s\n", g_ov_upperdir);
    return 0;
}

struct fs_driver *overlayfs_get_driver(void)
{
    return &overlay_driver;
}

int overlayfs_register(void)
{
    overlay_ops.name = "overlay";
    overlay_ops.create = overlay_create;
    overlay_ops.mkdir = overlay_mkdir;
    overlay_ops.open = overlay_open;
    overlay_ops.read = overlay_read;
    overlay_ops.write = overlay_write;
    overlay_ops.release = overlay_release;
    overlay_ops.sync = overlay_sync;
    overlay_ops.chmod = overlay_chmod;
    overlay_ops.link = overlay_link;
    overlay_ops.rename = overlay_rename;
    overlay_ops.unlink = overlay_unlink;
    overlay_driver.ops = &overlay_ops;
    overlay_driver.driver_data = (void *)&overlay_driver;
    return fs_register_driver(&overlay_driver);
}

int overlayfs_unregister(void)
{
    overlay_active = 0;
    return fs_unregister_driver(&overlay_driver);
}
