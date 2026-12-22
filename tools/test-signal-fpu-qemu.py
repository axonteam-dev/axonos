#!/usr/bin/env python3
"""Verify that returning from a signal preserves interrupted XMM registers."""
from pathlib import Path
import os

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "signal-fpu-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
if os.environ.get("AXON_QEMU_CPU"):
    needle = '"-smp", str(args.cpus), "-vga", args.vga,'
    assert source.count(needle) == 1
    source = source.replace(needle, '"-cpu", os.environ["AXON_QEMU_CPU"], ' + needle)
if os.environ.get("AXON_TEST_ALTSTACK"):
    needle = '"-ffreestanding", "-fno-stack-protector", "-fcf-protection=none",'
    assert source.count(needle) == 1
    source = source.replace(needle, needle + ' "-DAXON_TEST_ALTSTACK",')
namespace = {"__file__": str(runner), "__name__": "axon_signal_fpu"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
