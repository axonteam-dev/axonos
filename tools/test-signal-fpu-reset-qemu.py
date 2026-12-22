#!/usr/bin/env python3
"""Verify Linux's null signal fpstate reset."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "signal-fpu-reset-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
needle = '"-smp", str(args.cpus), "-vga", args.vga,'
assert source.count(needle) == 1
source = source.replace(needle, '"-cpu", "max", ' + needle)
namespace = {"__file__": str(runner), "__name__": "axon_signal_fp_reset"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
