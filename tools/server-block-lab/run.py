#!/usr/bin/env python3
"""Boot a private Axon image with disposable QEMU disks and check block I/O."""
import argparse
import os
from pathlib import Path
import selectors
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
CONTROLLERS = {
    "ide": ["-device", "ide-hd,drive=disk,bus=ide.0"],
    "ahci": ["-device", "ich9-ahci,id=ctl",
             "-device", "ide-hd,drive=disk,bus=ctl.0"],
    "nvme": ["-device", "nvme,drive=disk,serial=AXONTEST"],
    "pvscsi": ["-device", "pvscsi,id=ctl",
               "-device", "scsi-hd,drive=disk,bus=ctl.0"],
}


def build_test_image(workdir, kernel):
    root = workdir / "root"
    init = root / "usr/lib/systemd/systemd"
    init.parent.mkdir(parents=True)
    subprocess.run(
        ["cc", "-nostdlib", "-static", "-no-pie", "-O2", "-ffreestanding",
         "-fno-stack-protector", "-fcf-protection=none",
         str(ROOT / "tools/server-block-lab/guest.c"), "-o", str(init)],
        check=True,
    )

    iso_tree = workdir / "iso"
    boot = iso_tree / "boot"
    (boot / "grub").mkdir(parents=True)
    subprocess.run(
        ["mksquashfs", str(root), str(boot / "initfs.sfs"), "-noappend",
         "-comp", "gzip", "-processors", "2"],
        check=True, stdout=subprocess.DEVNULL,
    )
    (boot / "kernel").write_bytes(kernel.read_bytes())
    (boot / "initfs.sfs").write_bytes((ROOT / "build/axonos.sfs").read_bytes())
    (boot / "grub/grub.cfg").write_text(
        'set timeout=0\nmenuentry "test" {\n'
        ' linux /boot/kernel axon.init=systemd\n'
        ' initrd /boot/initfs.sfs\n}\n'
    )
    image = workdir / "test.iso"
    subprocess.run(
        ["grub-mkrescue", "-o", str(image), str(iso_tree)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    return image


def run_guest(image, disk, controller, timeout):
    command = [
        "qemu-system-x86_64", "-machine",
        "pc,accel=tcg" if controller == "ide" else "q35,accel=tcg",
        "-m", "3072" if controller == "ide" else "1024",
        "-smp", "1" if controller == "ide" else "2", "-cdrom", str(image), "-boot", "d",
        "-display", os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
            (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
        "-monitor", "none", "-serial", "stdio",
        "-nic", "none", "-no-reboot",
        "-drive", f"file={disk},format=raw,if=none,id=disk",
        *CONTROLLERS[controller],
    ]
    process = subprocess.Popen(
        command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    log = bytearray()
    deadline = time.monotonic() + timeout
    try:
        with selectors.DefaultSelector() as selector:
            selector.register(process.stdout, selectors.EVENT_READ)
            while time.monotonic() < deadline:
                for key, _ in selector.select(timeout=1):
                    log.extend(key.fileobj.read1(65536))
                if b"AXON_BLOCK_PASS" in log or b"AXON_BLOCK_FAIL_" in log:
                    break
                if process.poll() is not None:
                    break
    finally:
        if process.poll() is None:
            process.terminate()
        process.wait(timeout=10)
        process.stdout.close()

    if b"AXON_BLOCK_PASS" not in log:
        details = log[-10000:].decode(errors="replace")
        raise RuntimeError(f"{controller}: no guest PASS\n{details}")


def verify_disk(disk, controller):
    with disk.open("rb") as stream:
        stream.seek(512)
        sector = stream.read(512)
        stream.seek(2558)
        unaligned = stream.read(5)
        stream.seek(4096)
        large_transfer = stream.read(128 * 1024)

    expected_sector = bytes((index ^ 0xa5) & 0xff for index in range(512))
    expected_large = bytes(
        ((index * 73 + 19) ^ (index >> 8)) & 0xff
        for index in range(128 * 1024)
    )
    if (sector != expected_sector or unaligned != b"\x00\x7a\x6b\x5c\x00"
            or large_transfer != expected_large):
        raise RuntimeError(f"{controller}: host disk contents differ")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", required=True, type=Path)
    parser.add_argument("--timeout", type=int, default=45)
    parser.add_argument("--controller", choices=CONTROLLERS, action="append")
    args = parser.parse_args()
    if not args.kernel.is_file() or args.timeout < 1:
        parser.error("kernel must exist and timeout must be positive")

    with tempfile.TemporaryDirectory(prefix="axon-block-lab-", dir="/tmp/opencode") as tmp:
        workdir = Path(tmp)
        image = build_test_image(workdir, args.kernel)
        for controller in args.controller or CONTROLLERS:
            disk = workdir / f"{controller}.img"
            with disk.open("wb") as stream:
                stream.write(b"\x31" * 512)
                stream.truncate(32 * 1024 * 1024)

            run_guest(image, disk, controller, args.timeout)
            verify_disk(disk, controller)
            print(f"PASS: {controller}: block I/O, flush and host verification",
                  flush=True)


if __name__ == "__main__":
    main()
