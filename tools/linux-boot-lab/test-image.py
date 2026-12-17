#!/usr/bin/env python3
"""Boot a built image and SquashFS in diskless BIOS QEMU; capture VGA and serial."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("initfs", type=Path)
    parser.add_argument("output_dir", type=Path, help="new directory for ISO and diagnostics")
    parser.add_argument("--seconds", type=int, default=100)
    args = parser.parse_args()
    if args.seconds <= 0:
        parser.error("--seconds must be positive")
    for tool in ("grub-mkrescue", "xorriso", "qemu-system-x86_64"):
        if not shutil.which(tool):
            raise SystemExit(f"missing {tool}")
    if not args.image.is_file() or not args.initfs.is_file():
        raise SystemExit("missing image or initfs")
    if args.initfs.stat().st_size > 512 * 1024 * 1024:
        raise SystemExit("initfs exceeds 512 MiB")
    with args.initfs.open("rb") as f:
        if f.read(4) != b"hsqs":
            raise SystemExit("initfs is not SquashFS")
    out = args.output_dir.absolute()
    out.mkdir()  # Never overwrite existing artifacts.
    boot = out / "iso/boot"
    (boot / "grub").mkdir(parents=True)
    shutil.copyfile(args.image, boot / "linux-image")
    shutil.copyfile(args.initfs, boot / "initfs.sfs")
    (boot / "grub/grub.cfg").write_text(
        "serial --unit=0 --speed=115200\nterminal_output serial\n"
        "set timeout=0\nset default=0\nmenuentry 'AxonOS' {\n"
        " linux /boot/linux-image axon.init=systemd\n"
        " initrd /boot/initfs.sfs\n}\n")
    iso, serial, vga = out / "test.iso", out / "serial.log", out / "vga.ppm"
    subprocess.run(["grub-mkrescue", "-o", str(iso), str(out / "iso")], check=True)
    proc = subprocess.Popen(
        ["qemu-system-x86_64", "-machine", "pc,accel=tcg", "-m", "2048",
         "-cdrom", str(iso), "-boot", "d", "-display",
         os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
             (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
         "-serial", "file:" + str(serial), "-monitor", "stdio",
         "-no-reboot", "-no-shutdown"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    try:
        time.sleep(args.seconds)
        commands = f"info registers\nscreendump {json.dumps(str(vga))}\nquit\n"
        monitor, _ = proc.communicate(commands.encode(), timeout=15)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    (out / "monitor.log").write_bytes(monitor)
    if proc.returncode != 0 or not vga.is_file():
        raise SystemExit("QEMU or screenshot failed; inspect diagnostics")
    print(f"Captured VGA: {vga}\nSerial: {serial}\nRegisters: {out / 'monitor.log'}")
    print("Inspect diagnostics manually; this test does not assert systemd or full boot.")


if __name__ == "__main__":
    main()
