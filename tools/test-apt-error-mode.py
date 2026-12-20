#!/usr/bin/env python3
"""APT must report unavailable indexes as failure without touching host state."""
from pathlib import Path
import argparse
import os
import shutil
import socket
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--image", type=Path,
                    help="run the image's apt-get in a disposable user-namespace chroot")
args = parser.parse_args()
apt = shutil.which("apt-get")
if not apt and not args.image:
    print("SKIP: apt-get is unavailable")
    sys.exit(0)
with tempfile.TemporaryDirectory(prefix="axon-apt-error-mode-", dir="/tmp/opencode") as tmp:
    root = Path(tmp)
    if args.image:
        image_root = root / "root"
        subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                        "-d", str(image_root), str(args.image.resolve())],
                       check=True, stdout=subprocess.DEVNULL)
        test_dir = image_root / "tmp/axon-apt-error-test"
        test_dir.mkdir(parents=True)
        prefix = ["unshare", "-Ur", "chroot", str(image_root), "/usr/bin/apt-get"]
        apt_dir = "/tmp/axon-apt-error-test"
    else:
        test_dir = root
        prefix = [apt]
        apt_dir = str(root)
    # Reserve a loopback port without listening, so connecting fails locally.
    guard = socket.socket()
    guard.bind(("127.0.0.1", 0))
    port = guard.getsockname()[1]
    (test_dir / "sources.list").write_text(
        f"deb http://127.0.0.1:{port}/debian stable main\n")
    (test_dir / "lists/partial").mkdir(parents=True)
    command = [
        *prefix, "-o", f"Dir::Etc::sourcelist={apt_dir}/sources.list",
        "-o", "Dir::Etc::sourceparts=-",
        "-o", f"Dir::State::lists={apt_dir}/lists",
        "-o", "APT::Sandbox::User=root",
        "-o", "Acquire::Retries=0",
        "-o", "Acquire::http::Timeout=1",
        "-o", "APT::Update::Error-Mode=any",
        "update",
    ]
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=30,
                                env=dict(os.environ, LC_ALL="C"))
    finally:
        guard.close()
    if result.returncode == 0 or "Failed to fetch" not in result.stderr:
        raise SystemExit(f"FAIL: expected APT fetch failure (rc={result.returncode})\n"
                         f"{result.stdout}\n{result.stderr}")
print("PASS: APT error mode rejects an unavailable local mirror")
