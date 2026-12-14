#!/usr/bin/env python3
"""Verify kernel tinfl at O0/O2; optional CPU benchmark, not an XFCE FPS test."""
import argparse
import ctypes
from pathlib import Path
import random
import statistics
import subprocess
import tempfile
import time
import zlib

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--benchmark", action="store_true")
parser.add_argument("--sample", type=Path, help="optional real executable/library sample")
args = parser.parse_args()
rng = random.Random(2026)
samples = [
    b"x", bytes(range(256)) * 512, b"\0" * 131072,
    (b"/usr/lib/x86_64-linux-gnu/ xfce4-panel dbus Xorg\n" * 4096)[:131072],
    rng.randbytes(131072),
]
for length in (7, 127, 4095, 4096, 32767, 65536):
    samples.append(rng.randbytes(length))
if args.sample:
    data = args.sample.read_bytes()
    samples.extend(data[i:i + 131072] for i in range(0, min(len(data), 1048576), 131072))
with tempfile.TemporaryDirectory(prefix="axon-inflate-perf-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    stub = tmp / "log.c"
    stub.write_text("#include <stddef.h>\n"
                    "extern void *malloc(size_t);\nextern void free(void *);\n"
                    "extern void *realloc(void *, size_t);\n"
                    "void *kmalloc(size_t n) { return malloc(n); }\n"
                    "void *krealloc(void *p, size_t n) { return realloc(p, n); }\n"
                    "void kfree(void *p) { free(p); }\n"
                    "void klogprintf(const char *format, ...) { (void)format; }\n")
    timings = {}
    for optimization in ("-O0", "-O2"):
        library = tmp / f"inflate{optimization}.so"
        subprocess.run(["cc", "-shared", "-fPIC", "-fno-builtin",
                        "-mgeneral-regs-only", "-fno-stack-protector", optimization,
                        "-I", str(ROOT / "inc"), str(ROOT / "fs/virt/zlib_inflate.c"),
                        str(stub), "-o", str(library)], check=True)
        lib = ctypes.CDLL(str(library))
        inflate = lib.zlib_inflate
        inflate.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t),
                            ctypes.c_void_p, ctypes.c_size_t]
        inflate.restype = ctypes.c_int
        for data in samples:
            for level in (0, 1, 6, 9):
                compressed = zlib.compress(data, level)
                out = ctypes.create_string_buffer(len(data) + 32)
                got = ctypes.c_size_t()
                assert inflate(out, len(data), ctypes.byref(got), compressed, len(compressed)) == 0
                assert got.value == len(data) and out.raw[:got.value] == data
                assert out.raw[len(data):] == b"\0" * 32
                assert inflate(out, len(data), ctypes.byref(got),
                               compressed, len(compressed) - 1) != 0
                if len(data) > 1:
                    assert inflate(out, len(data) - 1, ctypes.byref(got),
                                   compressed, len(compressed)) != 0
        print(f"PASS: tinfl {optimization}: exact output, bounds, truncated streams")
        if args.benchmark:
            blocks = [(zlib.compress(data), ctypes.create_string_buffer(len(data)), len(data))
                      for data in samples if len(data) == 131072]
            measurements = []
            total = sum(size for _, _, size in blocks) * 32
            for _ in range(5):
                start = time.perf_counter()
                for _ in range(32):
                    for compressed, out, size in blocks:
                        got = ctypes.c_size_t()
                        assert inflate(out, size, ctypes.byref(got),
                                       compressed, len(compressed)) == 0
                measurements.append(time.perf_counter() - start)
            elapsed = statistics.median(measurements)
            timings[optimization] = elapsed
            print(f"BENCH: {optimization} {total / 1048576:.0f} MiB in {elapsed:.4f}s "
                  f"({total / 1048576 / elapsed:.1f} MiB/s, host CPU)")
    if timings:
        print(f"BENCH: decoder-only speedup {timings['-O0'] / timings['-O2']:.2f}x; "
              "not total program startup or VMware desktop FPS")
