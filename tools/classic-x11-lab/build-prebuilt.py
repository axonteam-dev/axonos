#!/usr/bin/env python3
"""Build a separate desktop SquashFS using host Linux, never the running guest."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
if os.environ.get("AXON_PREBUILT_USERNS") != "1":
    os.environ["AXON_PREBUILT_USERNS"] = "1"
    os.execvp("unshare", ["unshare", "--user", "--map-root-user", "--map-auto",
                          sys.executable, str(Path(__file__).resolve()), *sys.argv[1:]])

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--source", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
source = args.source.resolve(strict=True)
output = args.output.resolve()
if output.exists() or output == source:
    parser.error("output must be a new file, distinct from the source")
if not output.parent.is_dir():
    parser.error("output directory must already exist")

with tempfile.TemporaryDirectory(prefix="axon-prebuilt-", dir="/tmp/opencode") as tmp:
    work = Path(tmp)
    root = work / "root"
    subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                    "-d", str(root), str(source)], check=True, stdout=subprocess.DEVNULL)
    resolv = root / "etc/resolv.conf"
    if not resolv.is_symlink():
        raise RuntimeError("expected an image-provided resolv.conf symlink")
    original_resolv = resolv.readlink()
    resolv.unlink()
    resolv.write_text(Path("/etc/resolv.conf").read_text())
    policy = root / "usr/sbin/policy-rc.d"
    if policy.exists() or policy.is_symlink():
        raise RuntimeError("refusing to overwrite image policy-rc.d")
    policy.write_text("#!/bin/sh\nexit 101\n")
    policy.chmod(0o755)
    command = [
        "bwrap", "--die-with-parent",
        "--unshare-pid", "--unshare-ipc", "--unshare-uts",
        "--bind", str(root), "/", "--proc", "/proc", "--dev", "/dev",
        "--tmpfs", "/tmp", "--setenv", "DEBIAN_FRONTEND", "noninteractive",
        "--setenv", "LC_ALL", "C",
        "--setenv", "PATH", "/usr/sbin:/usr/bin:/sbin:/bin", "/bin/sh", "-ec",
        """apt-get -o APT::Sandbox::User=root -o APT::Update::Error-Mode=any update
apt-get -o APT::Sandbox::User=root -y --reinstall --no-install-recommends install \
 xserver-xorg-core xserver-xorg-video-fbdev xserver-xorg-input-evdev xinit \
 twm xterm x11-apps x11-utils x11-xserver-utils xfonts-base xkb-data \
 x11-xkb-utils xauth firefox-esr mesa-utils libgl1-mesa-dri libglx-mesa0
"""]
    subprocess.run(command, check=True)
    policy.unlink()
    resolv.unlink()
    resolv.symlink_to(original_resolv)
    (root / "etc/axon-classic-prebuilt").write_text("disposable desktop fixture\n")
    temporary_output = work / "desktop.sfs"
    subprocess.run(["mksquashfs", str(root), str(temporary_output), "-noappend",
                    "-comp", "gzip", "-processors", "2"],
                   check=True, stdout=subprocess.DEVNULL)
    with output.open("xb") as dest, temporary_output.open("rb") as src:
        shutil.copyfileobj(src, dest)
print(f"Prebuilt desktop archive: {output}", flush=True)
