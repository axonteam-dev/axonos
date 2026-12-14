#!/usr/bin/env python3
"""Exercise the real VFS mount/unmount and regular-file bind functions."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "fs/fs.c").read_text()


def function(name):
    try:
        start = source.index(f"int {name}(")
    except ValueError:
        start = source.index(f"uint64_t {name}(")
    return source[start:source.index("\n}\n", start) + 3]


mount = function("fs_mount")
mount_ref = function("fs_mount_with_ref")
bind = function("fs_bind_mount_file")
bind_dir = function("fs_bind_mount_dir")
move_mount = function("fs_mount_move")
mount_contains = source[source.index("static int fs_mount_path_contains("):]
mount_contains = mount_contains[:mount_contains.index("\n}") + 3]
private_tmpfs = function("fs_mount_private_tmpfs")
unmount = function("fs_unmount")
get_source = function("fs_mount_get_source")
get_source_locked = function("fs_mount_get_source_locked")
set_source = function("fs_mount_set_source")
set_source_locked = function("fs_mount_set_source_locked")
mount_flags = function("fs_mount_flags")
mount_flags_locked = function("fs_mount_flags_locked")
set_flags = function("fs_mount_set_flags")
set_flags_locked = function("fs_mount_set_flags_locked")
update_flags = function("fs_mount_update_flags")
update_flags_locked = function("fs_mount_update_flags_locked")
is_readonly = function("fs_mount_is_readonly")
translate = source[source.index("static int fs_translate_mount_path("):]
translate = translate[:translate.index("\n}") + 3]
translate_locked = source[source.index("static int fs_translate_mount_path_locked("):]
translate_locked = translate_locked[:translate_locked.index("\n}") + 3]
private_check = source[source.index("static int fs_private_source_denied("):]
private_check = private_check[:private_check.index("\n}") + 3]
exact = source[source.index("struct fs_driver *fs_get_mount_driver_exact("):]
exact = exact[:exact.index("\n}\n") + 3]
exact_locked = source[source.index("static struct fs_driver *fs_get_mount_driver_exact_locked("):]
exact_locked = exact_locked[:exact_locked.index("\n}\n") + 3]
covers = source[source.index("static int fs_mount_covers_path("):]
covers = covers[:covers.index("\n}\n") + 3]
match = source[source.index("static struct fs_driver *fs_match_mount("):]
match = match[:match.index("\n}\n") + 3]
match_locked = source[source.index("static struct fs_driver *fs_match_mount_locked("):]
match_locked = match_locked[:match_locked.index("\n}\n") + 3]
get_driver = source[source.index("struct fs_driver *fs_get_mount_driver("):]
get_driver = get_driver[:get_driver.index("\n}\n") + 3]
get_index = function("fs_get_mount_index")
get_index_locked = function("fs_get_mount_index_locked")
new_device = source[source.index("static uint64_t fs_new_mount_device("):]
new_device = new_device[:new_device.index("\n}\n") + 3]
get_device = source[source.index("uint64_t fs_get_mount_device("):]
get_device = get_device[:get_device.index("\n}\n") + 3]
get_ref = source[source.index("struct fs_mount_ref *fs_get_mount_ref("):]
get_ref = get_ref[:get_ref.index("\n}\n") + 3]
get_ref_device = source[source.index("struct fs_mount_ref *fs_get_mount_ref_by_device("):]
get_ref_device = get_ref_device[:get_ref_device.index("\n}\n") + 3]

program = (r'''
#define _DEFAULT_SOURCE
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <pthread.h>
#include <mount_ref.h>
#define MAX_FS_MOUNTS 16
#define FS_MOUNT_RDONLY 1ULL
struct fs_driver_ops { const char *name; };
struct fs_driver { int id; struct fs_driver_ops *ops; };
struct mount_entry {
    char path[64];
    size_t path_len;
    struct fs_driver *driver;
    unsigned int refs;
    uint64_t device;
    struct fs_mount_ref *object;
    uint64_t flags;
    uint8_t bind_directory;
    char bind_source[64];
    char source[256];
};
static struct mount_entry init_mounts[MAX_FS_MOUNTS], child_mounts[MAX_FS_MOUNTS];
static int init_mount_count, child_mount_count;
static struct mount_entry *active_mounts = init_mounts;
static int *active_mount_count = &init_mount_count;
#define g_mounts active_mounts
#define g_mount_count (*active_mount_count)
static struct fs_driver_ops proc_ops = {"proc"}, overlay_ops = {"overlay"},
                            tmpfs_ops = {"tmpfs"}, ext2_ops = {"ext2"},
                            autofs_ops = {"autofs"};
static struct fs_driver tmpfs = {3, &tmpfs_ops};
static struct fs_driver ext2 = {4, &ext2_ops};
static struct fs_driver autofs = {5, &autofs_ops};
static uint32_t next_mount_minor = 2;
static int object_released;
static void release_object(struct fs_mount_ref *ref) {
    (void)ref; __atomic_add_fetch(&object_released, 1, __ATOMIC_RELAXED);
}
static pthread_mutex_t mount_lock = PTHREAD_MUTEX_INITIALIZER;
static void ns_mount_table_lock(unsigned long *flags) {
    *flags = 0; assert(pthread_mutex_lock(&mount_lock) == 0);
}
static void ns_mount_table_unlock(unsigned long flags) {
    (void)flags; assert(pthread_mutex_unlock(&mount_lock) == 0);
}
static int fs_path_is_private_mount_backing(const char *path) {
    return path && strncmp(path, "/run/.axon-private-tmpfs-", 25) == 0;
}
static void fs_ensure_ramfs_mountpoint_dir(const char *path) { (void)path; }
static int ramfs_mkdir(const char *path) { (void)path; return 0; }
static int ramfs_chmod(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
static int ramfs_remove(const char *path) { (void)path; return 0; }
static int vfs_stat(const char *path, struct stat *st) {
    if (strcmp(path, "/run/machine-id") == 0 || strcmp(path, "/etc/machine-id") == 0)
        st->st_mode = S_IFREG | 0644;
    else if (strcmp(path, "/source") == 0 || strcmp(path, "/target") == 0 ||
             strcmp(path, "/run") == 0 || strcmp(path, "/tmp") == 0 ||
             strncmp(path, "/run/.axon-private-tmpfs-", 25) == 0)
        st->st_mode = S_IFDIR | 0755;
    else
        return -1;
    return 0;
}
''' + new_device + covers + match_locked + match + get_driver + get_index_locked + get_index + get_device + get_ref + get_ref_device + exact_locked + exact + get_source_locked + get_source + set_source_locked + set_source + mount_flags_locked + mount_flags + set_flags_locked + set_flags + update_flags_locked + update_flags + is_readonly +
    translate_locked + translate + private_check + mount_ref + mount + bind + bind_dir + mount_contains + move_mount + private_tmpfs + unmount + r'''
static void *lookup_worker(void *unused) {
    (void)unused;
    for (int i = 0; i < 50000; i++) {
        uint64_t device;
        struct fs_mount_ref *ref = fs_get_mount_ref("/race/item", &device);
        if (ref) { assert(device != 0); fs_mount_ref_put(ref); }
    }
    return NULL;
}
int main(void) {
    struct fs_driver proc = {1, &proc_ops}, overlay = {2, &overlay_ops};
    char source[256];
    assert(fs_mount("/", &overlay) == 0);
    struct fs_mount_ref object;
    fs_mount_ref_init(&object, release_object);
    assert(fs_mount_with_ref("/managed", &autofs, &object) == 0);
    uint64_t managed_device;
    struct fs_mount_ref *held = fs_get_mount_ref("/managed/a", &managed_device);
    assert(held == &object && managed_device == fs_get_mount_device("/managed"));
    assert(fs_mount("/managed", &proc) == 0);
    assert(fs_get_mount_ref("/managed", NULL) == NULL);
    struct fs_mount_ref *covered = fs_get_mount_ref_by_device("/managed/", managed_device);
    assert(covered == &object);
    assert(fs_get_mount_ref_by_device("/managed", managed_device + 1) == NULL);
    fs_mount_ref_put(covered);
    assert(fs_unmount("/managed") == 0);
    assert(fs_unmount("/managed") == 0);
    fs_mount_ref_put(&object);
    assert(!object_released);
    fs_mount_ref_put(held);
    assert(object_released == 1);
    struct fs_mount_ref race;
    fs_mount_ref_init(&race, release_object);
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, lookup_worker, NULL));
    for (int i = 0; i < 10000; i++) {
        assert(fs_mount_with_ref("/race", &autofs, &race) == 0);
        assert(fs_unmount("/race") == 0);
    }
    assert(!pthread_join(worker, NULL));
    fs_mount_ref_put(&race);
    assert(object_released == 2);
    struct fs_mount_ref moved_over;
    fs_mount_ref_init(&moved_over, release_object);
    assert(fs_mount("/source", &ext2) == 0);
    assert(fs_mount_with_ref("/target", &autofs, &moved_over) == 0);
    fs_mount_ref_put(&moved_over);
    assert(fs_mount_move("/source", "/target") == 0);
    assert(object_released == 3);
    assert(fs_unmount("/target") == 0);
    struct fs_mount_ref saturated;
    fs_mount_ref_init(&saturated, release_object);
    saturated.refs = UINT32_MAX;
    assert(fs_mount_with_ref("/managed", &autofs, &saturated) == -1);
    assert(fs_get_mount_driver_exact("/managed") == NULL);
    assert(fs_mount_update_flags("/plain/path", 8, 0, 0) == 0);
    assert(fs_mount_flags("/another/path") == 8); /* operate on containing root mount */
    assert(fs_mount_update_flags("/plain/path", 0, 8, 0) == 0);
    assert(fs_mount_flags("/another/path") == 0);
    assert(fs_mount_get_source(0, source, sizeof(source)) == 0);
    assert(strcmp(source, "") == 0);
    assert(fs_mount("/proc", &proc) == 0);
    uint64_t first_proc_device = fs_get_mount_device("/proc");
    assert(fs_mount("/proc", &proc) == 0);
    assert(fs_get_mount_device("/proc") != first_proc_device);
    assert(g_mount_count == 3);
    assert(fs_mount_set_source("/proc", "second") == 0);
    assert(fs_mount_set_flags("/proc", 1) == 0);
    assert(fs_mount("/proc", &overlay) == 0);
    assert(fs_mount_set_source("/proc", "top") == 0);
    assert(fs_mount_get_source(fs_get_mount_index("/proc/a"), source, sizeof(source)) == 0);
    assert(strcmp(source, "top") == 0);
    assert(fs_get_mount_driver("/proc/a") == &overlay);
    assert(fs_get_mount_driver_exact("/proc/") == &overlay);
    assert(fs_mount_flags("/proc/a") == 0);
    assert(fs_mount_update_flags("/proc/a", 8, 0, 0) == 0);
    assert(fs_mount_flags("/proc") == 8);
    assert(fs_mount_update_flags("/proc", 4, 0, 1) == 0);
    assert(fs_mount_flags("/proc") == 12);
    assert(fs_unmount("/proc") == 0);
    assert(fs_get_mount_driver("/proc/a") == &proc);
    assert(fs_mount_flags("/proc") == 1);
    assert(fs_mount_get_source(fs_get_mount_index("/proc"), source, sizeof(source)) == 0);
    assert(strcmp(source, "second") == 0);
    assert(fs_unmount("/proc") == 0);
    assert(fs_get_mount_driver_exact("/proc") == &proc);
    assert(fs_get_mount_device("/proc") == first_proc_device);
    assert(fs_mount_flags("/proc") == 0);
    assert(fs_unmount("/proc") == 0);
    assert(fs_get_mount_driver_exact("/proc") == NULL);
    assert(fs_unmount("/proc") == -1);
    assert(fs_get_mount_driver_exact("/") == &overlay);
    assert(fs_mount("/mnt", &ext2) == 0);
    assert(fs_mount_set_source("/mnt", "/dev/sda1") == 0);
    assert(fs_mount_get_source(1, source, sizeof(source)) == 0);
    assert(strcmp(source, "/dev/sda1") == 0);
    assert(fs_unmount("/mnt") == 0);
    assert(fs_mount("/run", &tmpfs) == 0);
    uint64_t run_device = fs_get_mount_device("/run");
    assert(fs_bind_mount_file("/run/machine-id", "/etc/machine-id") == 0);
    assert(fs_get_mount_driver_exact("/etc/machine-id") == &tmpfs);
    assert(strcmp(g_mounts[g_mount_count - 1].bind_source, "/run/machine-id") == 0);
    assert(fs_mount_get_source(g_mount_count - 1, source, sizeof(source)) == 0);
    assert(strcmp(source, "/run/machine-id") == 0);
    assert(fs_unmount("/etc/machine-id") == 0);
    assert(fs_get_mount_driver_exact("/etc/machine-id") == NULL);
    assert(fs_mount("/source", &ext2) == 0);
    assert(fs_mount_set_flags("/source", 1 | 4 | 8) == 0);
    assert(fs_bind_mount_dir("/source", "/target", 0) == 0);
    assert(g_mounts[g_mount_count - 1].bind_directory);
    assert(fs_mount_set_flags("/target", 4096 | 16384) == 0);
    assert((fs_mount_flags("/target") & (1 | 4 | 8)) == (1 | 4 | 8));
    assert(fs_mount_set_flags("/target", 32 | 4096) == 0); /* bind remount,rw */
    assert(!fs_mount_is_readonly("/target/sub/file"));
    assert(fs_mount_set_flags("/target", 32 | 4096 | 1) == 0); /* bind remount,ro */
    assert(fs_mount_is_readonly("/target/sub/file"));
    char translated[128];
    assert(fs_translate_mount_path("/target/sub/file", translated, sizeof(translated)) == 0);
    assert(strcmp(translated, "/source/sub/file") == 0);
    assert(fs_mount("/target", &proc) == 0);
    assert(fs_translate_mount_path("/target/sub/file", translated, sizeof(translated)) == 0);
    assert(strcmp(translated, "/target/sub/file") == 0);
    assert(fs_get_mount_driver("/target/sub/file") == &proc);
    assert(fs_mount_move("/target", "/source") == -1);
    assert(fs_mount("/target/child", &tmpfs) == 0);
    assert(fs_unmount("/target") == -1);
    assert(fs_unmount("/target/child") == 0);
    assert(fs_unmount("/target") == 0);
    assert(fs_translate_mount_path("/target/sub/file", translated, sizeof(translated)) == 0);
    assert(strcmp(translated, "/source/sub/file") == 0);
    assert(fs_unmount("/target") == 0);
    assert(!fs_mount_is_readonly("/target/sub/file"));
    assert(fs_mount("/source/nested", &proc) == 0);
    assert(fs_mount("/source", &tmpfs) == -1);
    assert(fs_mount("/target", &tmpfs) == 0);
    assert(fs_mount("/target/old", &proc) == 0);
    assert(fs_mount_move("/source", "/target") == 0);
    assert(fs_get_mount_driver_exact("/source") == NULL);
    assert(fs_get_mount_driver_exact("/source/nested") == NULL);
    assert(fs_get_mount_driver_exact("/target") == &ext2);
    assert(fs_get_mount_driver_exact("/target/nested") == &proc);
    assert(fs_get_mount_driver_exact("/target/old") == NULL);
    memcpy(child_mounts, init_mounts, sizeof(init_mounts));
    child_mount_count = init_mount_count;
    active_mounts = child_mounts;
    active_mount_count = &child_mount_count;
    assert(fs_get_mount_device("/run") == run_device);
    assert(fs_mount("/run", &proc) == 0);
    assert(fs_get_mount_driver("/run/a") == &proc);
    assert(fs_mount_private_tmpfs("/tmp", 2, 1, S_IFDIR | 01777) == 0);
    assert(fs_translate_mount_path("/tmp/a", translated, sizeof(translated)) == 0);
    assert(strcmp(translated, "/run/.axon-private-tmpfs-00000002-00000001/a") == 0);
    assert(fs_private_source_denied(translated));
    assert(fs_unmount("/tmp") == 0);
    assert(fs_mount("/tmp", &autofs) == 0);
    assert(fs_mount("/tmp/child", &proc) == 0);
    assert(fs_mount_private_tmpfs("/tmp", 2, 2, S_IFDIR | 0755) == -1);
    assert(fs_unmount("/tmp/child") == 0);
    assert(fs_mount_private_tmpfs("/tmp", 2, 3, S_IFDIR | 0755) == 0);
    assert(fs_get_mount_driver_exact("/tmp") != &autofs);
    assert(fs_unmount("/tmp") == 0);
    assert(fs_get_mount_driver_exact("/tmp") == &autofs);
    active_mounts = init_mounts;
    active_mount_count = &init_mount_count;
    assert(fs_get_mount_driver("/run/a") == &tmpfs);
    assert(fs_get_mount_device("/run") == run_device);
    active_mounts = child_mounts;
    active_mount_count = &child_mount_count;
    assert(fs_unmount("/run") == 0);
    assert(fs_get_mount_driver("/run/a") == &tmpfs);
    active_mounts = init_mounts;
    active_mount_count = &init_mount_count;
    assert(fs_get_mount_driver_exact("/tmp") == NULL); /* sibling namespace cannot see it */
    assert(fs_private_source_denied("/run/.axon-private-tmpfs-00000002-00000001/a"));
    __atomic_store_n(&next_mount_minor, (1u << 20) - 1, __ATOMIC_RELAXED);
    assert(fs_new_mount_device() == 0xfff000ffULL);
    assert(fs_new_mount_device() == 0);
    assert(fs_new_mount_device() == 0); /* exhausted allocator never wraps */
    puts("PASS: namespace mount tables, private tmpfs source isolation, bind translation and RO flags");
}
''')

with tempfile.TemporaryDirectory(prefix="axon-mount-stack-") as tmp:
    path = Path(tmp) / "test.c"
    binary = Path(tmp) / "test"
    path.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", "-pthread", "-I", str(root / "inc"),
                    str(path), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
