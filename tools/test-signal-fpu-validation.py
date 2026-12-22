#!/usr/bin/env python3
"""Exercise validation of untrusted signal FPU images without privileged XRSTOR."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "cpu/fpu.c").read_text()
start = src.index("size_t fpu_signal_image_size(void)")
body = src[start:]
program = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
static uint8_t fpu_initial_state[4096] __attribute__((aligned(64)));
static uint32_t fpu_state_size = 832;
static uint64_t fpu_xcr0_mask = 7;
static int fpu_use_xsave = 1, fpu_initial_ready = 1, restores;
static void fpu_save_area(void *p) {
    uint32_t mxcsr = 0x1f80, mask = 0xffbf;
    uint64_t features = 7;
    memcpy((uint8_t*)p + 24, &mxcsr, 4);
    memcpy((uint8_t*)p + 28, &mask, 4);
    memcpy((uint8_t*)p + 512, &features, 8);
}
static void fpu_restore_area(const void *p) { (void)p; restores++; }
""" + body + r"""
int main(void) {
    uint8_t data[896] __attribute__((aligned(64)));
    uint32_t mask = 0xffbf;
    memcpy(fpu_initial_state + 28, &mask, 4);
    size_t n = fpu_signal_image_size();
    assert(n == 836 && fpu_signal_save(data, n) == 0);
    assert(fpu_signal_restore(data, n) == 0 && restores == 1);
    data[27] |= 0x80; /* invalid MXCSR bit */
    assert(fpu_signal_restore(data, n) < 0 && restores == 1);
    assert(fpu_signal_save(data, n) == 0);
    data[528] = 1; /* reserved XSAVE header byte */
    assert(fpu_signal_restore(data, n) < 0 && restores == 1);
    assert(fpu_signal_save(data, n) == 0);
    data[512] |= 0x80; /* unsupported state component */
    assert(fpu_signal_restore(data, n) < 0 && restores == 1);
    assert(fpu_signal_save(data, n) == 0);
    data[832] = 0;
    assert(fpu_signal_restore(data, n) < 0 && restores == 1);
    assert(fpu_signal_restore(data + 1, n) < 0 && restores == 1);
    fpu_use_xsave = 0; fpu_state_size = 512;
    n = fpu_signal_image_size();
    assert(n == 512 && fpu_signal_save(data, n) == 0);
    assert(fpu_signal_restore(data, n) == 0 && restores == 2);
    fpu_signal_reset();
    assert(restores == 3);
}
"""
with tempfile.TemporaryDirectory(prefix="axon-fpu-validation-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: malformed FPU signal images rejected before hardware restore")
