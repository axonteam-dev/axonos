#!/usr/bin/env python3
"""Verify timeout/getent can run in a disposable copy of the actual LiveCD."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
with tempfile.TemporaryDirectory(prefix="axon-live-preflight-", dir="/tmp/opencode") as tmp:
    extracted = Path(tmp) / "root"
    subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                    "-d", str(extracted), str(root / "build/axonos.sfs")],
                   check=True, stdout=subprocess.DEVNULL)
    source = runner.read_text()
    source = source.replace('HERE / "guest.c"', 'HERE / "live-preflight-guest.c"')
    anchor = '        init.parent.mkdir(parents=True)\n'
    assert source.count(anchor) == 1
    source = source.replace(anchor,
        '        shutil.move(' + repr(str(extracted)) + ', out / "root")\n', 1)
    anchor = '        subprocess.run(["cc", "-nostdlib",'
    assert source.count(anchor) == 1
    source = source.replace(anchor, '        init.unlink()\n' + anchor, 1)
    line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
    assert source.count(line) == 1
    source = source.replace(line, "")
    namespace = {"__file__": str(runner), "__name__": "axon_live_preflight_guest"}
    exec(compile(source, str(runner), "exec"), namespace)
    raise SystemExit(namespace["main"]())
