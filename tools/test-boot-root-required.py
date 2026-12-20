#!/usr/bin/env python3
"""A requested persistent root must not silently fall back to a live root."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "core/entry/init.c").read_text()
start = source.index("static int boot_mount_requested_root(void)")
end = source.index("\n}\n", start) + 3
entry = source[source.index("if (boot_mount_requested_root() != 0)"):]
assert entry.index('asm volatile("cli; hlt"') < entry.index("boot_try_run_init()")
select_start = source.index("static void boot_select_init(")
select_end = source.index("\n}\n", select_start)
assert "boot_resolve_root_identifier" not in source[select_start:select_end]
program = r'''
#include <assert.h>
static char axon_root_dev[64];
static int axon_root_requested;
static int resolver_result, resolver_calls;
static int boot_resolve_root_identifier(const char *path) {
    (void)path; resolver_calls++; return resolver_result;
}
static void klogprintf(const char *format, ...) { (void)format; }
#ifdef EXT2_SUPPORT
static int result, calls;
static int boot_mount_disk_root(void) { calls++; return result; }
#endif
''' + source[start:end] + r'''
int main(void) {
    assert(boot_mount_requested_root() == 0);
    axon_root_requested = 1;
    assert(boot_mount_requested_root() == -1); /* malformed root= */
    axon_root_dev[0] = '/';
    resolver_result = -1;
    assert(boot_mount_requested_root() == -1 && resolver_calls == 1);
    resolver_result = 0;
#ifdef EXT2_SUPPORT
    result = -1;
    assert(boot_mount_requested_root() == -1 && calls == 1);
    result = 0;
    assert(boot_mount_requested_root() == 0 && calls == 2);
#else
    assert(boot_mount_requested_root() == -1);
#endif
}
'''
with tempfile.TemporaryDirectory(prefix="axon-root-required-", dir="/tmp/opencode") as tmp:
    src, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    src.write_text(program)
    for flags in ([], ["-DEXT2_SUPPORT=1"]):
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        *flags, str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
print("PASS: missing or unsupported requested root cannot start live init")
