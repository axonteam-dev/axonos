#!/usr/bin/env python3
"""Dirty device tracking must retain failed writes and failed flushes."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "drv/disk/disk.c").read_text()

def extract(name):
    start = src.index("int " + name + "(")
    brace = src.index("{", start)
    depth = 0
    for end in range(brace, len(src)):
        depth += (src[end] == "{") - (src[end] == "}")
        if not depth:
            return src[start:end + 1]
    raise ValueError(name)

fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define DISK_MAX_DEVICES 16
#define DISK_SECTOR_SIZE 512
#define DISK_ERR_IO (-5)
#define DISK_ERR_BUSY (-16)
#define DISK_ERR_UNSUPPORTED (-95)
typedef struct disk_ops {
    const char *name;
    int (*init)(void);
    int (*read)(int, uint32_t, void *, uint32_t);
    int (*write)(int, uint32_t, const void *, uint32_t);
    int (*flush)(int);
} disk_ops_t;
static disk_ops_t *g_disks[DISK_MAX_DEVICES];
static int g_disk_count;
static uint8_t g_disk_needs_flush[DISK_MAX_DEVICES];
static int g_disk_io_lock;
static int busy, write_result, flush_result[2], flush_calls[2];
static int try_acquire(int *l) { (void)l; return !busy; }
static void release(int *l) { (void)l; }
static int rd(int id, uint32_t lba, void *b, uint32_t n) {
    (void)id; (void)lba; (void)b; (void)n; return 0;
}
static int wr(int id, uint32_t lba, const void *b, uint32_t n) {
    (void)id; (void)lba; (void)b; (void)n; return write_result;
}
static int fl(int id) { flush_calls[id]++; return flush_result[id]; }
''' + '\n'.join(extract(n) for n in
                ("disk_write_sectors", "disk_flush", "disk_flush_dirty",
                 "disk_update_sectors")) + r'''
int main(void) {
    disk_ops_t ops = { .read = rd, .write = wr, .flush = fl };
    char data[512] = {0}, scratch[512];
    g_disks[0] = g_disks[1] = &ops; g_disk_count = 2;
    assert(disk_flush_dirty() == 0 && !flush_calls[0] && !flush_calls[1]);
    write_result = -5;
    assert(disk_write_sectors(0, 0, data, 1) == -5);
    write_result = 0;
    assert(disk_update_sectors(1, 0, scratch, 1, 2, data, 5) == 0);
    flush_result[0] = -5;
    assert(disk_flush_dirty() == -5);
    assert(flush_calls[0] == 1 && flush_calls[1] == 1);
    assert(g_disk_needs_flush[0] && !g_disk_needs_flush[1]);
    busy = 1;
    assert(disk_flush_dirty() == DISK_ERR_BUSY && g_disk_needs_flush[0]);
    busy = 0; flush_result[0] = 0;
    assert(disk_flush_dirty() == 0 && !g_disk_needs_flush[0]);
    assert(flush_calls[0] == 2 && flush_calls[1] == 1);
    assert(disk_write_sectors(1, 0, data, 1) == 0);
    assert(disk_flush(1) == 0 && !g_disk_needs_flush[1]);
    ops.flush = 0;
    write_result = -5;
    assert(disk_update_sectors(1, 0, scratch, 1, 2, data, 5) == -5);
    assert(disk_flush_dirty() == DISK_ERR_UNSUPPORTED && g_disk_needs_flush[1]);
    ops.flush = fl;
    assert(disk_flush_dirty() == 0 && !g_disk_needs_flush[1]);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-disk-flush-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(fixture)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=undefined", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: dirty disks survive write/flush failures until a successful barrier")
