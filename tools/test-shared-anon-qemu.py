#!/usr/bin/env python3
"""Run test-shared-anon.c in a disposable, diskless AxonOS BIOS VM.

The supplied ISO must contain /boot/axon, /boot/initfs.sfs and GRUB fonts.
Neither it nor the build tree is modified. One single-vCPU VM is run.
"""
import argparse
import os
from pathlib import Path
import selectors
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
PASS = b"PASS: shared anonymous zero, independent mappings, fork and munmap"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    parser.add_argument("--image", type=Path,
                        help="Linux-protocol kernel image, instead of /boot/axon")
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--log", type=Path, help="copy serial output here")
    args = parser.parse_args()
    if not args.iso.is_file() or (args.image and not args.image.is_file()):
        parser.error("input image does not exist")
    with tempfile.TemporaryDirectory(prefix="axon-shared-anon-", dir="/tmp/opencode") as tmp:
        out = Path(tmp)
        boot = out / "iso/boot"
        (boot / "grub").mkdir(parents=True)
        extracts = ["-extract", "/boot/initfs.sfs", str(out / "original.sfs"),
                    "-extract", "/boot/grub/fonts", str(boot / "grub/fonts")]
        if not args.image:
            extracts += ["-extract", "/boot/axon", str(boot / "axon")]
        with (out / "prepare.log").open("w") as log:
            def run(*cmd):
                subprocess.run(cmd, check=True, stdout=log, stderr=subprocess.STDOUT)

            run("xorriso", "-osirrox", "on", "-indev", str(args.iso.resolve()), *extracts)
            root = out / "root"
            run("unsquashfs", "-d", str(root), str(out / "original.sfs"))
            for source, target in ((ROOT / "tools/autofs-test/axon-init.c", out / "init"),
                                   (ROOT / "tools/test-shared-anon.c", out / "fixture")):
                run("cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-no-pie", "-fcf-protection=none", str(source), "-o", str(target))
            for source, target in ((out / "init", root / "usr/lib/systemd/systemd"),
                                   (out / "fixture", root / "autofs-guest")):
                target.unlink(missing_ok=True)
                shutil.copyfile(source, target)
                target.chmod(0o755)
            run("mksquashfs", str(root), str(boot / "initfs.sfs"),
                "-noappend", "-comp", "gzip", "-processors", "2")
            if args.image:
                shutil.copyfile(args.image, boot / "axon")
            (boot / "grub/grub.cfg").write_text(
                'set timeout=0\nset default=0\ninsmod all_video\ninsmod gfxterm\n'
                'loadfont /boot/grub/fonts/unicode.pf2\n'
                'set gfxmode=1024x768x32,800x600x32,auto\nset gfxpayload=keep\n'
                'terminal_output gfxterm\nmenuentry "shared anon fixture" {\n'
                ' linux /boot/axon axon.init=systemd\n initrd /boot/initfs.sfs\n}\n')
            run("grub-mkrescue", "-o", str(out / "test.iso"), str(out / "iso"))

        proc = subprocess.Popen(
            ["qemu-system-x86_64", "-machine", "pc,accel=tcg", "-cpu", "max",
             "-m", "2048", "-smp", "1", "-cdrom", str(out / "test.iso"),
             "-boot", "d", "-display", os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                 (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
             "-monitor", "none",
             "-serial", "stdio", "-nic", "none", "-no-reboot", "-no-shutdown"],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        data = bytearray()
        try:
            deadline = time.monotonic() + args.timeout
            with selectors.DefaultSelector() as selector:
                selector.register(proc.stdout, selectors.EVENT_READ)
                while PASS not in data:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0 or not selector.select(remaining):
                        raise RuntimeError("guest timeout")
                    chunk = os.read(proc.stdout.fileno(), 8192)
                    if not chunk:
                        raise RuntimeError("guest exited")
                    data.extend(chunk)
                    if b"FAIL:" in data or b"AUTOFS_AXON_FIXTURE_EXEC" in data:
                        raise RuntimeError("guest fixture failed")
            print("PASS: AxonOS shared-anon fixture, BIOS/QEMU, smp=1")
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            proc.stdout.close()
            if args.log:
                args.log.write_bytes(data)
            if PASS not in data:
                print("serial tail:", bytes(data[-4000:]).decode(errors="replace"))


if __name__ == "__main__":
    main()
