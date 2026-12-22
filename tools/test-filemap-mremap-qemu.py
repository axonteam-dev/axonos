#!/usr/bin/env python3
"""Verify a moved private file mapping retains private and lazy data."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "filemap-mremap-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
needle = '        boot = out / "iso/boot"\n'
assert source.count(needle) == 1
source = source.replace(needle, '        (out / "root/jit-fixture").write_bytes(b"A"*4096 + b"B"*4096 + b"C"*4096)\n' + needle)
namespace = {"__file__": str(runner), "__name__": "axon_filemap_mremap"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
