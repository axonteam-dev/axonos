#!/usr/bin/env python3
"""Build a test ISO from a private extracted root, leaving the shared cache alone."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--kernel", required=True, type=Path)
parser.add_argument("--output", required=True, type=Path)
args = parser.parse_args()
output = args.output.resolve()
if output.exists() or output.with_suffix(".sfs").exists():
    parser.error("output ISO or SFS already exists")
if not args.kernel.is_file():
    parser.error("kernel does not exist")
with tempfile.TemporaryDirectory(prefix="axon-test-live-build-", dir="/tmp/opencode") as tmp:
    extracted = Path(tmp) / "root"
    subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                    "-d", str(extracted), str(root / "build/axonos.sfs")],
                   check=True, stdout=subprocess.DEVNULL)
    env = dict(os.environ, GLIBC_ROOTFS=str(extracted), REBUILD_INITFS="1")
    subprocess.run([str(root / "tools/build-glibc-iso.sh"),
                    str(output), str(args.kernel.resolve())], check=True, env=env)
    listing = subprocess.run(
        ["unsquashfs", "-ll", str(output.with_suffix(".sfs")),
         "usr/lib/systemd/systemd-udevd",
         "usr/lib/systemd/system/systemd-udev-trigger.service"],
        check=True, capture_output=True, text=True).stdout
    for path in ("systemd-udevd", "systemd-udev-trigger.service"):
        if path not in listing:
            raise RuntimeError(f"built SFS is missing {path}")
    installer = subprocess.run(
        ["unsquashfs", "-cat", str(output.with_suffix(".sfs")),
         "usr/local/sbin/axon-install"],
        check=True, capture_output=True, text=True).stdout
    for required in ("timeout 15 getent ahostsv4", "APT::Update::Error-Mode=any"):
        if required not in installer:
            raise RuntimeError(f"built installer is missing {required}")
print(f"PASS: disposable LiveCD built with udev: {output}")
