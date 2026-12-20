#!/usr/bin/env python3
"""Verify ext2 sync persists the superblock and propagates device flush errors."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "fs/virt/ext2.c").read_text()
assert "ext2_ops.sync = ext2_sync;" in source
start = source.index("int ext2_sync_mount(")
brace = source.index("{", start)
depth = 0
for end in range(brace, len(source)):
    depth += (source[end] == "{") - (source[end] == "}")
    if depth == 0:
        break
mount_function = source[start:end + 1]
start = source.index("static int ext2_sync(")
brace = source.index("{", start)
depth = 0
for end in range(brace, len(source)):
    depth += (source[end] == "{") - (source[end] == "}")
    if depth == 0:
        break
function = source[start:end + 1]

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct ext2_super_block { uint32_t values[4]; };
struct ext2_mount {
    void *image;
    size_t img_size;
    int device_id;
    uint32_t start_lba;
    struct ext2_super_block sb;
    int write_started;
};
struct ext2_file_handle { uint32_t inode_no; };
struct fs_file { void *driver_private; };
static struct ext2_mount *g_ext2;
static uint8_t disk_sb[1024];
static int read_result, write_result, flush_result;
static int read_calls, write_calls, flush_calls;
static uint32_t read_lba, write_lba, flush_device;
static uint32_t read_count, write_count;

static int ext2_refresh_file(struct fs_file *file) { return file ? 0 : -1; }
static int disk_read_sectors(int device, uint32_t lba, void *buf, uint32_t count) {
    assert(device == 3);
    read_calls++; read_lba = lba; read_count = count;
    if (read_result) return read_result;
    memcpy(buf, disk_sb, sizeof(disk_sb));
    return 0;
}
static int disk_write_sectors(int device, uint32_t lba, const void *buf, uint32_t count) {
    assert(device == 3);
    write_calls++; write_lba = lba; write_count = count;
    if (write_result) return write_result;
    memcpy(disk_sb, buf, sizeof(disk_sb));
    return 0;
}
static int disk_flush(int device) {
    flush_calls++; flush_device = (uint32_t)device;
    return flush_result;
}
''' + mount_function + '\n' + function + r'''
int main(void) {
    struct ext2_mount mount = { .device_id = 3, .start_lba = 40,
                                .sb = { .values = { 10, 20, 30, 40 } } };
    struct ext2_file_handle handle = { .inode_no = 12 };
    struct fs_file file = { .driver_private = &handle };
    memset(disk_sb, 0xa5, sizeof(disk_sb));
    assert(ext2_sync_mount() == 0);
    g_ext2 = &mount;

    assert(ext2_sync(&file) == 0);
    assert(read_calls == 0 && write_calls == 0 && flush_calls == 0);
    mount.write_started = 1;
    assert(ext2_sync(&file) == 0);
    assert(read_calls == 1 && read_lba == 42 && read_count == 2);
    assert(write_calls == 1 && write_lba == 42 && write_count == 2);
    assert(flush_calls == 1 && flush_device == 3);
    assert(memcmp(disk_sb, &mount.sb, sizeof(mount.sb)) == 0);
    for (size_t i = sizeof(mount.sb); i < sizeof(disk_sb); i++)
        assert(disk_sb[i] == 0xa5);

    flush_result = -95;
    assert(ext2_sync(&file) == -95);
    flush_result = 0;
    write_result = -1;
    assert(ext2_sync(&file) == -5);
    assert(flush_calls == 2);

    uint8_t image[2048] = {0};
    mount.image = image;
    mount.img_size = sizeof(image);
    read_calls = write_calls = flush_calls = 0;
    assert(ext2_sync(&file) == 0);
    assert(read_calls == 0 && write_calls == 0 && flush_calls == 0);
    assert(memcmp(image + 1024, &mount.sb, sizeof(mount.sb)) == 0);
    puts("PASS: ext2 sync writes superblock and requires device flush");
}
'''

with tempfile.TemporaryDirectory(prefix="axon-ext2-sync-") as tmp:
    source_path, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    source_path.write_text(fixture)
    subprocess.run(
        ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
         "-fsanitize=undefined", str(source_path), "-o", str(binary)],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
