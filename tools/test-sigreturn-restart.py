#!/usr/bin/env python3
"""Verify restart classification for a signal delivered during rt_sigreturn."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "syscall/dispatch/syscall_dispatch.c").read_text()
start = source.index("static int syscall_is_norestart(")
end = source.index("\n}", start) + 2
program = r"""
#include <assert.h>
#include <stdint.h>
enum { SYS_poll=7, SYS_select=23, SYS_rt_sigreturn=15, SYS_rt_sigsuspend=130 };
""" + source[start:end] + r"""
int main(void) {
    assert(syscall_is_norestart(SYS_rt_sigreturn));
    assert(syscall_is_norestart(SYS_poll));
    assert(!syscall_is_norestart(0)); /* read */
}
"""
with tempfile.TemporaryDirectory(prefix="axon-restart-") as tmp:
    src, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: rt_sigreturn cannot be restarted as the interrupted syscall")
