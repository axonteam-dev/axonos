#!/usr/bin/env python3
"""Verify overlay directory identities inside a disposable VM without disks."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text()
source = source.replace('HERE / "guest.c"', 'HERE / "overlay-dirent-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
namespace = {"__file__": str(runner), "__name__": "axon_overlay_dirent_guest"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
