#!/usr/bin/env python3
"""Verify that only filesystems with a safe sync operation report success."""
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def extract_function(path, signature):
    source = (ROOT / path).read_text()
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        depth += (source[index] == "{") - (source[index] == "}")
        if depth == 0:
            return source[start:index + 1]
    raise ValueError(f"unclosed function: {signature}")


program = r'''
#include <assert.h>
#include <stdio.h>
#include <stddef.h>

#define EINVAL 22
#define EOPNOTSUPP 95
#define FS_TYPE_PIPE 3
#define FS_TYPE_SOCKET 4
enum { OV_LAYER_UPPER = 1, OV_LAYER_LOWER = 2, OV_LAYER_MERGED_DIR = 3 };

struct fs_file {
    void *fs_private;
    void *driver_private;
    int type;
};
struct fs_driver_ops {
    int (*sync)(struct fs_file *);
};
struct fs_driver {
    struct fs_driver_ops *ops;
    void *driver_data;
};
struct overlay_file_handle {
    int layer;
    struct fs_file *inner;
};
static int ramfs_identity, disk_identity;
static struct fs_driver ramfs_driver, overlay_driver, persistent_driver;
static struct fs_driver *upper;
static struct fs_driver *g_drivers[3];
static int g_drivers_count;

static struct fs_driver *ramfs_get_driver(void) { return &ramfs_driver; }
static struct fs_driver *ov_upper(void) { return upper; }
'''
program += "\n" + extract_function("fs/fs.c", "static int fs_file_matches_driver(")
program += "\n" + extract_function("fs/fs.c", "struct fs_driver *fs_get_file_driver(")
program += "\n" + extract_function("fs/fs.c", "int fs_sync_file(")
program += "\n" + extract_function("fs/virt/ramfs.c", "static int ramfs_sync(")
program += "\n" + extract_function("fs/virt/overlayfs.c", "static int overlay_sync(")
program += r'''
int main(void)
{
    struct fs_driver_ops ramfs_ops = { .sync = ramfs_sync };
    struct fs_driver_ops overlay_ops = { .sync = overlay_sync };
    struct fs_driver_ops unsupported_ops = { 0 };
    ramfs_driver = (struct fs_driver){ &ramfs_ops, &ramfs_identity };
    overlay_driver = (struct fs_driver){ &overlay_ops, &overlay_driver };
    persistent_driver = (struct fs_driver){ &unsupported_ops, &disk_identity };
    g_drivers[0] = &ramfs_driver;
    g_drivers[1] = &overlay_driver;
    g_drivers[2] = &persistent_driver;
    g_drivers_count = 3;
    upper = &ramfs_driver;

    struct fs_file memory = { &ramfs_identity, &ramfs_identity, 0 };
    struct fs_file disk = { &disk_identity, &disk_identity, 0 };
    struct overlay_file_handle handle = { OV_LAYER_UPPER, &memory };
    struct fs_file overlay = { &overlay_driver, &handle, 0 };
    assert(fs_sync_file(&memory) == 0);
    assert(fs_sync_file(&overlay) == 0);
    assert(fs_sync_file(&disk) == -EOPNOTSUPP);

    handle.layer = OV_LAYER_MERGED_DIR;
    handle.inner = NULL;
    assert(fs_sync_file(&overlay) == 0);
    handle.layer = OV_LAYER_LOWER;
    handle.inner = &disk;
    assert(fs_sync_file(&overlay) == 0);
    upper = &persistent_driver;
    assert(fs_sync_file(&overlay) == -EOPNOTSUPP);
    upper = &ramfs_driver;
    handle.layer = OV_LAYER_UPPER;
    assert(fs_sync_file(&overlay) == -EOPNOTSUPP);
    assert(fs_sync_file(NULL) == -EOPNOTSUPP);
    puts("PASS: RAM-backed sync succeeds; persistent sync fails closed");
}
'''

with tempfile.TemporaryDirectory(prefix="axon-fs-sync-", dir="/tmp/opencode") as tmp:
    directory = Path(tmp)
    source = directory / "test.c"
    executable = directory / "test"
    source.write_text(program)
    subprocess.run(
        ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
         str(source), "-o", str(executable)],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
