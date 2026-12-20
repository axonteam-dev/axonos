#!/usr/bin/env python3
"""An untouched ext2 mount must not write its superblock on unmount."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "fs/virt/ext2.c").read_text()
start = src.index("void ext2_unmount_cleanup(void)")
end = src.index("\nstruct fs_driver *ext2_get_driver", start)
sync_start = src.index("int ext2_sync_mount(void)")
sync_end = src.index("\n}\n", sync_start) + 2
program = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
struct ext2_super_block { uint32_t value; };
struct ext2_mount {
    void *image; size_t img_size; int device_id; uint32_t start_lba;
    struct ext2_super_block sb; int write_started;
};
struct fs_driver { void *driver_data; };
static struct fs_driver ext2_driver;
static struct ext2_mount *g_ext2;
static int reads, writes, flushes;
static int busy;
static int ext2_has_open_files(void) { return busy; }
static int disk_read_sectors(int dev, uint32_t off, void *p, int n) {
    (void)dev; (void)off; (void)n; reads++; memset(p, 0, 1024); return 0;
}
static int disk_write_sectors(int dev, uint32_t off, const void *p, int n) {
    (void)dev; (void)off; (void)p; (void)n; writes++; return 0;
}
static int disk_flush(int dev) { (void)dev; flushes++; return 0; }
static void klogprintf(const char *s) { (void)s; }
static void kfree(void *p) { free(p); }
''' + src[sync_start:sync_end] + '\n' + src[start:end] + r'''
int main(void) {
    g_ext2 = calloc(1, sizeof(*g_ext2)); g_ext2->device_id = 0;
    busy = 1; ext2_unmount_cleanup(); assert(g_ext2 && !reads && !writes);
    busy = 0;
    ext2_unmount_cleanup(); assert(!reads && !writes && !g_ext2);
    g_ext2 = calloc(1, sizeof(*g_ext2)); g_ext2->device_id = 0;
    g_ext2->write_started = 1;
    ext2_unmount_cleanup(); assert(reads == 1 && writes == 1 && flushes == 1 && !g_ext2);
    uint8_t image[2048] = {0};
    g_ext2 = calloc(1, sizeof(*g_ext2));
    g_ext2->image = image; g_ext2->img_size = sizeof(image);
    g_ext2->sb.value = 42;
    ext2_unmount_cleanup(); assert(image[1024] == 0);
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="axon-ext2-unmount-", dir="/tmp/opencode") as tmp:
    c, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(c), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: untouched ext2 unmount does not write")
