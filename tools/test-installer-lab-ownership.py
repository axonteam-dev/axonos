#!/usr/bin/env python3
"""Repacking a disposable root must preserve numeric owners from its source."""
import importlib.util
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("copy_lab", root / "tools/installer-copy-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)
with tempfile.TemporaryDirectory(prefix="axon-copy-owners-", dir="/tmp/opencode") as tmp:
    work = Path(tmp)
    original = work / "original"
    (original / "var/cache/partial").mkdir(parents=True)
    (original / "etc").mkdir()
    (original / "etc/passwd").write_text("root")
    pseudo = work / "original.pseudo"
    pseudo.write_text("var/cache/partial m 0700 42 65534\n")
    source = work / "source.sfs"
    lab.squashfs_create(original, source, pseudo)
    extracted = work / "extracted"
    subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                    "-d", str(extracted), str(source)],
                   check=True, stdout=subprocess.DEVNULL)
    new_pseudo = lab.ownership_overrides(extracted, source, work / "new.pseudo")
    target = work / "target.sfs"
    lab.squashfs_create(extracted, target, new_pseudo)
    listing = subprocess.check_output(["unsquashfs", "-lln", str(target)], text=True)
    partial = next(line for line in listing.splitlines() if line.endswith("/var/cache/partial"))
    passwd = next(line for line in listing.splitlines() if line.endswith("/etc/passwd"))
    assert partial.split()[1] == "42/65534"
    assert passwd.split()[1] == "0/0"
print("PASS: disposable SquashFS repack preserves root and numeric non-root ownership")
