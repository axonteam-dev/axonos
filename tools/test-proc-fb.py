#!/usr/bin/env python3
"""Check /proc/fb content follows real fbdev registration."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "fs/virt/procfs.c").read_text()
start = src.index("static ssize_t procfs_show_fb(")
end = src.index("\n}\n", start) + 3
assert '"keys", "mountinfo", "modules", "fb"' in src
assert 'strncmp(p, "fb", 2) == 0' in src
assert "file_id == 63" in src and "h->file_id = 63" in src
program = r'''
#include <assert.h>
#include <stddef.h>
#include <string.h>
#include <sys/types.h>
static int active;
static int fbdev_is_active(void) { return active; }
''' + src[start:end] + r'''
int main(void) {
    char buf[32] = {0};
    assert(procfs_show_fb(buf, sizeof(buf)) == 0);
    active = 1;
    assert(procfs_show_fb(buf, sizeof(buf)) == 9);
    assert(!memcmp(buf, "0 axonfb\n", 9));
    assert(procfs_show_fb(buf, 3) == 3 && !memcmp(buf, "0 a", 3));
    assert(procfs_show_fb(NULL, 3) == 0);
    assert(procfs_show_fb(buf, 0) == 0);
}
'''
with tempfile.TemporaryDirectory(prefix="axon-proc-fb-", dir="/tmp/opencode") as tmp:
    srcfile, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    srcfile.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(srcfile), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: /proc/fb reports active fbdev and stays empty without one")
