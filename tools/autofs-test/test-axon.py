#!/usr/bin/env python3
"""Build a private fixture ISO and run it diskless in BIOS/QEMU.

Never modifies the supplied ISO, initfs, or production build. Outputs and the
serial log are retained for diagnosis, including on failure.
"""
import argparse
import os
from pathlib import Path
import selectors
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
PASS = b"PASS: direct v5 READY and FAIL; mounts removed"


def command(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--image", type=Path, required=True, help="audited Linux-protocol Axon image")
    p.add_argument("--source-iso", type=Path, required=True, help="local trusted ISO supplying initfs")
    p.add_argument("--output-dir", type=Path, required=True, help="new directory, retained after test")
    p.add_argument("--smp", type=int, default=2)
    p.add_argument("--timeout", type=int, default=90)
    p.add_argument("--module", type=Path, help="autofs4.ko for a kernel configured AUTOFS_FS=m")
    p.add_argument("--ovmf-code", type=Path, help="optional non-Secure-Boot OVMF code")
    p.add_argument("--ovmf-vars", type=Path, help="OVMF vars template; copied, never modified")
    args = p.parse_args()
    if not args.image.is_file() or not args.source_iso.is_file():
        p.error("image and source ISO must exist")
    if args.output_dir.exists():
        p.error("output directory must not already exist")
    if args.smp < 1 or args.timeout < 1:
        p.error("smp and timeout must be positive")
    if bool(args.ovmf_code) != bool(args.ovmf_vars):
        p.error("ovmf-code and ovmf-vars must be supplied together")
    out = args.output_dir.resolve()
    out.mkdir(parents=True)
    iso = out / "iso"
    boot = iso / "boot"
    (boot / "grub").mkdir(parents=True)
    with (out / "prepare.log").open("w") as log:
        command("xorriso", "-osirrox", "on", "-indev", str(args.source_iso.resolve()),
                "-extract", "/boot/initfs.sfs", str(out / "original.sfs"),
                "-extract", "/boot/grub/fonts", str(boot / "grub/fonts"),
                stdout=log, stderr=subprocess.STDOUT)
        root = out / "root"
        command("unsquashfs", "-d", str(root), str(out / "original.sfs"),
                stdout=log, stderr=subprocess.STDOUT)
        for src, dst in (("axon-init.c", out / "fixture-init"),
                         ("autofs-guest.c", out / "fixture")):
            command("cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-no-pie", "-fcf-protection=none",
                    str(ROOT / "tools/autofs-test" / src), "-o", str(dst),
                    stdout=log, stderr=subprocess.STDOUT)
        # Replace only this disposable image's init. Do not follow a packaged
        # symlink out of the extracted tree.
        init = root / "usr/lib/systemd/systemd"
        if not init.parent.is_dir():
            raise RuntimeError("expected systemd rootfs")
        init.unlink(missing_ok=True)
        shutil.copyfile(out / "fixture-init", init)
        init.chmod(0o755)
        fixture = root / "autofs-guest"
        fixture.unlink(missing_ok=True)
        shutil.copyfile(out / "fixture", fixture)
        fixture.chmod(0o755)
        if args.module:
            command(sys.executable, str(ROOT / "tools/autofs-test/install-module.py"),
                    str(root), str(args.module.resolve()), stdout=log, stderr=subprocess.STDOUT)
        command("mksquashfs", str(root), str(boot / "initfs.sfs"),
                "-noappend", "-comp", "gzip", "-processors", "4",
                stdout=log, stderr=subprocess.STDOUT)
        shutil.copyfile(args.image, boot / "axon")
        (boot / "grub/grub.cfg").write_text(
            'set timeout=0\nset default=0\ninsmod all_video\ninsmod gfxterm\n'
            'loadfont /boot/grub/fonts/unicode.pf2\n'
            'set gfxmode=1024x768x32,800x600x32,auto\nset gfxpayload=keep\n'
            'terminal_output gfxterm\nmenuentry "AxonOS autofs fixture" {\n'
            ' linux /boot/axon axon.init=systemd\n initrd /boot/initfs.sfs\n}\n')
        command("grub-mkrescue", "-o", str(out / "test.iso"), str(iso),
                stdout=log, stderr=subprocess.STDOUT)
    qemu = ["qemu-system-x86_64", "-machine", "pc,accel=tcg", "-cpu", "max", "-m", "2048",
            "-smp", str(args.smp), "-cdrom", str(out / "test.iso"), "-boot", "d",
            "-display", os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
            "-monitor", "none", "-serial", "stdio",
            "-nic", "none", "-no-reboot", "-no-shutdown"]
    firmware = "BIOS"
    if args.ovmf_code:
        firmware = "OVMF (Secure Boot not tested)"
        shutil.copyfile(args.ovmf_vars, out / "ovmf-vars.fd")
        qemu += ["-drive", f"if=pflash,format=raw,readonly=on,file={args.ovmf_code.resolve()}",
                 "-drive", f"if=pflash,format=raw,file={out / 'ovmf-vars.fd'}"]
    proc = subprocess.Popen(qemu, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT)
    data = bytearray()
    try:
        deadline = time.monotonic() + args.timeout
        with (out / "serial.log").open("wb") as log, selectors.DefaultSelector() as sel:
            sel.register(proc.stdout, selectors.EVENT_READ)
            while PASS not in data:
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not sel.select(remaining):
                    raise RuntimeError(f"guest timeout; serial log: {out / 'serial.log'}")
                chunk = os.read(proc.stdout.fileno(), 8192)
                if not chunk:
                    raise RuntimeError(f"guest exited; serial log: {out / 'serial.log'}")
                log.write(chunk)
                log.flush()
                data.extend(chunk)
                if b"FAIL:" in data or b"AUTOFS_AXON_FIXTURE_EXEC" in data:
                    raise RuntimeError(f"guest failed; serial log: {out / 'serial.log'}")
        print(f"PASS: AxonOS direct-v5 fixture, diskless {firmware}/QEMU, smp={args.smp}")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        proc.stdout.close()


if __name__ == "__main__":
    main()
