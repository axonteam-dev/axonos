#!/usr/bin/env python3
"""Verify short-file MS_SYNC in a disposable VM without a disk."""
from pathlib import Path
import sys

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text()
source = source.replace('HERE / "guest.c"', 'HERE / "msync-guest.c"')
for flag, define in (("--coherence", "MSYNC_CHECK_COHERENCE"),
                     ("--file-write-visible", "MSYNC_CHECK_FILE_WRITE"),
                     ("--unmap-write", "MSYNC_CHECK_UNMAP_WRITE"),
                     ("--reclaim", "MSYNC_CHECK_RECLAIM"),
                     ("--reclaim-control", "MSYNC_CHECK_RECLAIM_CONTROL"),
                     ("--truncate", "MSYNC_CHECK_TRUNCATE"),
                     ("--truncate-pages", "MSYNC_CHECK_TRUNCATE_PAGES"),
                     ("--unlink", "MSYNC_CHECK_UNLINK"),
                     ("--two-maps", "MSYNC_CHECK_TWO_MAPS")):
    if flag in sys.argv:
        sys.argv.remove(flag)
        source = source.replace('["cc", ', f'["cc", "-D{define}", ', 1)
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
namespace = {"__file__": str(runner), "__name__": "axon_msync_guest"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
