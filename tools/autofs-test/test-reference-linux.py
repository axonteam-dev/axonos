#!/usr/bin/env python3
"""Run the autofs fixture in a diskless Linux reference VM, never on the host."""
import argparse
import os
from pathlib import Path
import selectors
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", required=True, type=Path,
                        help="Linux kernel image with built-in autofs and devtmpfs")
    parser.add_argument("--timeout", type=int, default=120)
    args = parser.parse_args()
    if not args.kernel.is_file():
        parser.error("kernel image does not exist")
    with tempfile.TemporaryDirectory(prefix="autofs-reference-", dir="/tmp/opencode") as tmp:
        root = Path(tmp) / "root"
        root.mkdir()
        for directory in ("dev", "run"):
            (root / directory).mkdir()
        for name, source in (("init", "reference-init.c"), ("autofs-guest", "autofs-guest.c")):
            subprocess.run(["cc", "-static", "-std=gnu11", "-O2", "-Wall",
                            "-Wextra", "-Werror", str(ROOT / "tools/autofs-test" / source),
                            "-o", str(root / name)], check=True)
        archive = Path(tmp) / "initramfs.cpio"
        paths = b".\0dev\0run\0init\0autofs-guest\0"
        with archive.open("wb") as output:
            subprocess.run(["cpio", "--null", "-o", "-H", "newc",
                            "--owner=0:0", "--quiet"],
                           cwd=root, input=paths, stdout=output, check=True)
        command = ["qemu-system-x86_64", "-nodefaults", "-machine", "pc,accel=tcg",
                   "-cpu", "max",
                   "-m", "512", "-smp", "2", "-kernel", str(args.kernel),
                   "-initrd", str(archive), "-append",
                   "console=ttyS0 rdinit=/init panic=-1",
                   "-display", os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                       (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
                   "-monitor", "none", "-serial", "stdio",
                   "-nic", "none", "-no-reboot"]
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        data = bytearray()
        try:
            deadline = time.monotonic() + args.timeout
            with selectors.DefaultSelector() as selector:
                selector.register(process.stdout, selectors.EVENT_READ)
                while b"AUTOFS_REFERENCE_GUEST_PASS" not in data:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0 or not selector.select(remaining):
                        raise RuntimeError(f"guest timeout; output tail: {bytes(data[-5000:])!r}")
                    part = os.read(process.stdout.fileno(), 4096)
                    if not part:
                        raise RuntimeError(f"guest exited; output tail: {bytes(data[-5000:])!r}")
                    data.extend(part)
                    if b"AUTOFS_REFERENCE_GUEST_FAIL" in data or b"AUTOFS_REFERENCE_SETUP_FAIL" in data:
                        raise RuntimeError(f"guest test failed: {bytes(data[-5000:])!r}")
            print("PASS: diskless Linux reference direct autofs READY and FAIL")
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            process.stdout.close()


if __name__ == "__main__":
    main()
