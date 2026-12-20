#!/usr/bin/env python3
"""Verify AF_UNIX stream progress across repeated full-buffer conditions."""
from pathlib import Path
import sys

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "unix-backpressure-guest.c"')
if "--listener" in sys.argv:
    sys.argv.remove("--listener")
    source = source.replace('["cc", ', '["cc", "-DUNIX_LISTENER_TEST", "-DUNIX_EPOLL_TEST", ', 1)
if "--epoll" in sys.argv:
    sys.argv.remove("--epoll")
    source = source.replace('["cc", ', '["cc", "-DUNIX_EPOLL_TEST", ', 1)
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
namespace = {"__file__": str(runner), "__name__": "axon_unix_backpressure"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
