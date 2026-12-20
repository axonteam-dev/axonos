#!/usr/bin/env python3
"""Boot a disposable VM and verify ext2 statfs and read-only mounting."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text()
source = source.replace('HERE / "guest.c"', 'HERE / "ext2-statfs-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
source = source.replace('        text = data.decode(errors="replace")',
                        '        print("QEMU return code:", proc.returncode)\n'
                        '        text = data.decode(errors="replace")', 1)
drive_anchor = '["qemu-system-x86_64", "-machine",'
assert source.count(drive_anchor) == 1
with tempfile.TemporaryDirectory(prefix="axon-ext2-guest-", dir="/tmp/opencode") as tmp:
    disk = Path(tmp) / "disk.img"
    with disk.open("wb") as stream:
        stream.truncate(32 * 1024 * 1024)
    subprocess.run(["mke2fs", "-q", "-t", "ext2", "-b", "4096", "-F", str(disk)],
                   check=True)
    before = hashlib.sha256(disk.read_bytes()).digest()
    source = source.replace(
        drive_anchor,
        '["qemu-system-x86_64", "-d", "guest_errors,cpu_reset", '
        '"-D", "/tmp/opencode/axonos-ext2-qemu-debug.log", "-drive", '
        + repr(f"file={disk},format=raw,if=ide,index=0")
        + ', "-machine",', 1)
    namespace = {"__file__": str(runner), "__name__": "axon_ext2_guest"}
    exec(compile(source, str(runner), "exec"), namespace)
    result = namespace["main"]()
    if hashlib.sha256(disk.read_bytes()).digest() != before:
        raise SystemExit("FAIL: read-only guest changed the disposable disk image")
    if result:
        raise SystemExit(result)
    print("PASS: disposable ext2 disk unchanged after read-only guest mount")
