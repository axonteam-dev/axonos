#!/usr/bin/env python3
"""The disk installer must refuse ambiguous targets and unconfirmed wipes."""
from pathlib import Path
import os
import subprocess
import tempfile

script = Path(__file__).resolve().parents[1] / "tools/axon-install-disk.sh"


def run(args, env=None, cwd=None, input_text=None):
    return subprocess.run(["/bin/sh", str(script), *args], env=env, cwd=cwd,
                          input=input_text, capture_output=True, text=True)

result = run([])
assert result.returncode == 2 and "--disk" in result.stderr

result = run(["--disk", "sda", "--yes-wipe"])
assert result.returncode == 2 and "usage:" in result.stderr

result = run(["--yes-wipe"])
assert result.returncode == 2 and "usage:" in result.stderr
result = run(["--disk", "/dev/sda", "--hostname", "bad name", "--yes-wipe"])
assert result.returncode == 2 and "hostname" in result.stderr
result = run(["--disk", "/dev/sda", "--hostname", "axon",
              "--proxy", "ftp://proxy", "--yes-wipe"])
assert result.returncode == 2 and "proxy" in result.stderr

with tempfile.TemporaryDirectory(prefix="axon-installer-") as tmp:
    root = Path(tmp)
    bin_dir = root / "bin"
    bin_dir.mkdir()
    calls = root / "calls"
    for tool in ("fdisk", "mkfs.ext2", "mount", "umount", "cp", "mkdir",
                 "grub-install", "blockdev", "mountpoint"):
        (bin_dir / tool).write_text("#!/bin/sh\nexit 0\n")
        (bin_dir / tool).chmod(0o755)
    env = dict(os.environ, PATH=str(bin_dir) + ":" + os.environ.get("PATH", "/usr/bin:/bin"))
    fake_disk = root / "sda"
    fake_disk.write_bytes(b"")
    result = run(["--disk", str(fake_disk), "--hostname", "axon",
                  ], env=env, input_text=f"{fake_disk}\n")
    assert result.returncode == 1 and "not a block device" in result.stderr

    result = run(["--disk", str(fake_disk), "--hostname", "axon"],
                 env=env, input_text="/dev/other\n")
    assert result.returncode == 2 and "confirmation did not match" in result.stderr

    result = run(["--disk", str(fake_disk), "--hostname", "axon"],
                 env=env, input_text="")
    assert result.returncode == 2 and "no confirmation received" in result.stderr

    result = run(["--disk", "/dev/sda", "--hostname", "axon",
                  "--yes-wipe"], env=env)
    assert result.returncode == 1 and "not a block device" in result.stderr

print("PASS: disk installer refuses unconfirmed and malformed invocations")
