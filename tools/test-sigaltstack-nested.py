#!/usr/bin/env python3
"""Check nested SA_ONSTACK selection against Linux's existing-stack behavior."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "syscall/dispatch/syscall_dispatch.c").read_text()
start = source.index("static uint64_t signal_pick_handler_rsp(")
end = source.index("\n}", start) + 2
function = source[start:end]
program = r"""
#include <assert.h>
#include <stdint.h>
#define SA_ONSTACK 0x08000000
#define SS_DISABLE 2
#define MINSIGSTKSZ_AXON 2048
#define MMIO_IDENTITY_LIMIT 0x100000000ULL
typedef struct { uint64_t flags; } user_sigaction_t;
typedef struct { uint64_t sas_ss_sp, sas_ss_size; int sas_ss_flags; } thread_t;
""" + function + r"""
int main(void) {
    thread_t t = { .sas_ss_sp = 0x400000, .sas_ss_size = 0x4000 };
    user_sigaction_t sa = { .flags = SA_ONSTACK };
    assert(signal_pick_handler_rsp(&t, &sa, 0x800000) == 0x404000);
    assert(signal_pick_handler_rsp(&t, &sa, 0x403000) == 0x403000);
    assert(signal_pick_handler_rsp(&t, &sa, 0x400000) == 0x404000);
    assert(signal_pick_handler_rsp(&t, &sa, 0x404000) == 0x404000);
    t.sas_ss_flags = SS_DISABLE;
    assert(signal_pick_handler_rsp(&t, &sa, 0x800000) == 0x800000);
    return 0;
}
"""
with tempfile.TemporaryDirectory(prefix="axon-sigaltstack-") as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: nested SA_ONSTACK keeps the current alternate stack pointer")
