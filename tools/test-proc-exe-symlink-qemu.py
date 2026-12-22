#!/usr/bin/env python3
"""Verify proc/self/exe for a real exec through a relative symlink."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "proc-exe-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
anchor = '        boot = out / "iso/boot"\n'
assert source.count(anchor) == 1
source = source.replace(anchor, '''        target = out / "root/usr/lib/firefox-esr/firefox-esr"
        target.parent.mkdir(parents=True)
        shutil.copy2(init, target)
        link = out / "root/usr/bin/firefox-esr"
        link.parent.mkdir(parents=True)
        link.symlink_to("../lib/firefox-esr/firefox-esr")
''' + anchor)
namespace = {"__file__": str(runner), "__name__": "axon_proc_exe"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
