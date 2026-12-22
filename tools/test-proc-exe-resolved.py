#!/usr/bin/env python3
"""Exercise executable-path snapshotting with a symlink target."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "cpu/thread/thread.c").read_text()
start = source.index("void thread_proc_exe_set(")
end = source.index("\n}", start) + 2
program = r'''
#include <assert.h>
#include <stddef.h>
#include <string.h>
typedef struct { char proc_exe[256]; } thread_t;
static int fs_resolve_symlink_path(const char *p, char *out, size_t size) {
    if (strcmp(p, "/usr/bin/firefox-esr")) return -1;
    const char *target = "/usr/lib/firefox-esr/firefox-esr";
    assert(strlen(target) + 1 <= size);
    strcpy(out, target);
    return 0;
}
''' + source[start:end] + r'''
int main(void) {
    thread_t t = {0};
    thread_proc_exe_set(&t, "/usr/bin/firefox-esr");
    assert(!strcmp(t.proc_exe, "/usr/lib/firefox-esr/firefox-esr"));
    thread_proc_exe_set(&t, "/bin/true");
    assert(!strcmp(t.proc_exe, "/bin/true"));
    thread_proc_exe_set(&t, NULL);
    assert(!t.proc_exe[0]);
    thread_proc_exe_set(NULL, "/bin/true");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-proc-exe-", dir="/tmp/opencode") as tmp:
    src, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: proc exe snapshot resolves executable symlinks")
