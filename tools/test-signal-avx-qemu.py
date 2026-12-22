#!/usr/bin/env python3
"""Verify AVX/YMM state across signal delivery on a QEMU AVX-capable CPU."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "signal-avx-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
needle = '"-smp", str(args.cpus), "-vga", args.vga,'
assert source.count(needle) == 1
source = source.replace(needle, '"-cpu", "max", ' + needle)
namespace = {"__file__": str(runner), "__name__": "axon_signal_avx"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
