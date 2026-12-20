#!/usr/bin/env python3
"""Verify /proc/devices reports registered block-device majors."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "fs/virt/procfs.c").read_text()
assert '"devices"' in source[source.index("static const char *top[]"):source.index("};", source.index("static const char *top[]"))]
assert 'first_len == 7 && strncmp(p, "devices", 7)' in source
assert 'if (file_id == 64) return procfs_show_devices' in source
start = source.index("static ssize_t procfs_show_devices(")
brace = source.index("{", start)
depth = 0
for end in range(brace, len(source)):
    depth += (source[end] == "{") - (source[end] == "}")
    if depth == 0:
        break
function = source[start:end + 1]

fixture = r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#define DISK_MAJOR_SD 8
#define DISK_MAJOR_SR 11
static const char *names[] = { "sda", "sda1", "sr0", "nvme0n1" };
static int devfs_block_count(void) {
    return (int)(sizeof(names) / sizeof(names[0]));
}
static int devfs_block_get(int index, char *out, size_t cap, int *did, uint32_t *sectors) {
    if (index < 0 || index >= devfs_block_count() || !out || cap == 0)
        return -1;
    snprintf(out, cap, "%s", names[index]);
    if (did) *did = index;
    if (sectors) *sectors = 2048;
    return 0;
}
''' + function + r'''
int main(void) {
    char out[256];
    ssize_t n = procfs_show_devices(out, sizeof(out), NULL);
    assert(n > 0 && (size_t)n == strlen(out));
    assert(strstr(out, "Character devices:\n\nBlock devices:\n"));
    assert(strstr(out, "   8 sd\n"));
    assert(strstr(out, "  11 sr\n"));
    assert(strstr(out, " 259 nvme\n"));
    assert(procfs_show_devices(NULL, sizeof(out), NULL) == 0);
    assert(procfs_show_devices(out, 1, NULL) == 1);
    puts("PASS: /proc/devices lists registered block-device majors");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-proc-devices-") as tmp:
    src, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    src.write_text(fixture)
    subprocess.run(
        ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
         "-fsanitize=undefined", str(src), "-o", str(binary)],
        check=True,
    )
    subprocess.run([str(binary)], check=True)
