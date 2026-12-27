#!/usr/bin/env python3
"""Verify that initrd staging is reusable and does not require the network."""
from pathlib import Path
import subprocess
import tempfile

repo = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="axon-initrd-test-", dir="/tmp/opencode") as tmp:
    work = Path(tmp)
    seed = work / "seed"
    boot = work / "boot"
    seed.mkdir()
    boot.mkdir()
    (seed / "example").write_text("first")
    archive = boot / "initfs.sfs"
    subprocess.run(["mksquashfs", str(seed), str(archive), "-all-root",
                    "-noappend", "-processors", "2"], check=True,
                   stdout=subprocess.DEVNULL)
    staging = work / "staging"
    command = ["make", "-C", str(repo), "initrd", f"ISO_BOOT={boot}",
               f"INITRD_ROOT={staging}"]
    subprocess.run(command, check=True)
    (staging / "example").write_text("changed")
    subprocess.run(command, check=True)
    contents = subprocess.check_output(["unsquashfs", "-cat", str(archive),
                                        "example"], text=True)
    assert contents == "changed", contents
print("PASS: initrd staging changes are preserved")
