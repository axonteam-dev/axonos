#!/usr/bin/env python3
"""Boot a disposable VM and test the core Unix98 PTY operations."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "pty-basic-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
namespace = {"__file__": str(runner), "__name__": "axon_pty_basic"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
