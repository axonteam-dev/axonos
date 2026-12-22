#!/usr/bin/env python3
"""Boot a diskless guest and verify unmapped low reads fail closed."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "low-fault-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
namespace = {"__file__": str(runner), "__name__": "axon_low_fault"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
