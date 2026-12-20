#!/usr/bin/env python3
"""Boot one disposable AxonOS VM with a tiny shared mmap init."""
import argparse
import os
from pathlib import Path
import selectors
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, default=ROOT / "build/axon",
                        help="Linux x86 boot-protocol image (default: build/axon)")
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("--cpus", type=int, default=1,
                        help="visible QEMU vCPUs (default: 1)")
    parser.add_argument("--vga", choices=("std", "cirrus", "vmware", "virtio"),
                        default="std", help="QEMU video adapter (default: std)")
    parser.add_argument("--log", type=Path, help="save full serial output")
    args = parser.parse_args()
    if not args.kernel.is_file() or args.timeout < 1 or args.cpus < 1 or args.cpus > 16:
        parser.error("kernel must exist, timeout must be positive and cpus must be 1..16")
    with tempfile.TemporaryDirectory(prefix="axon-shared-lab-", dir="/tmp/opencode") as tmp:
        out = Path(tmp)
        init = out / "root/usr/lib/systemd/systemd"
        init.parent.mkdir(parents=True)
        subprocess.run(["cc", "-nostdlib", "-static", "-no-pie", "-O2",
                        "-ffreestanding", "-fno-stack-protector", "-fcf-protection=none",
                        "-Wall", "-Wextra", "-Werror", str(HERE / "guest.c"),
                        "-o", str(init)], check=True)
        boot = out / "iso/boot"
        (boot / "grub").mkdir(parents=True)
        subprocess.run(["mksquashfs", str(out / "root"), str(boot / "initfs.sfs"),
                        "-noappend", "-comp", "gzip", "-processors", "1"],
                       check=True, stdout=subprocess.DEVNULL)
        shutil.copyfile(args.kernel, boot / "kernel")
        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")
        (boot / "grub/grub.cfg").write_text(
            'set timeout=0\nmenuentry "shared anon lab" {\n'
            ' linux /boot/kernel axon.init=systemd\n'
            ' initrd /boot/initfs.sfs\n}\n')
        subprocess.run(["grub-mkrescue", "-o", str(out / "test.iso"), str(out / "iso")],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        proc = subprocess.Popen(
            ["qemu-system-x86_64", "-machine", "q35,accel=tcg", "-m", "2048",
             "-smp", str(args.cpus), "-vga", args.vga,
             "-cdrom", str(out / "test.iso"), "-boot", "d",
             "-display", os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                 (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
             "-monitor", "none", "-serial", "stdio",
             "-nic", "none", "-no-reboot", "-no-shutdown"],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        data = bytearray()
        outcome = "timeout"
        try:
            deadline = time.monotonic() + args.timeout
            with selectors.DefaultSelector() as selector:
                selector.register(proc.stdout, selectors.EVENT_READ)
                while True:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0 or not selector.select(remaining):
                        break
                    chunk = os.read(proc.stdout.fileno(), 65536)
                    if not chunk:
                        outcome = "QEMU exited"
                        break
                    data.extend(chunk)
                    if b"SHARED_LAB PASS\n" in data:
                        outcome = "pass"
                        break
                    if b"SHARED_LAB FAIL " in data:
                        outcome = "guest failure"
                        break
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            proc.stdout.close()
            if args.log:
                args.log.write_bytes(data)
        text = data.decode(errors="replace")
        print("\n".join(line for line in text.splitlines() if "SHARED_LAB" in line))
        print("Outcome:", outcome)
        if outcome != "pass":
            print("Serial tail:\n" + text[-6000:])
            return 1
        return 0


if __name__ == "__main__":
    sys.exit(main())
