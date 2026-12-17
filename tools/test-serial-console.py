#!/usr/bin/env python3
"""Diskless BIOS smoke test of kernel and active tty output over COM1."""
import argparse
import os
import re
import selectors
import subprocess
import time
import shutil
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", nargs="?", default="build/axonos.iso", type=Path)
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--smp", type=int, default=2)
    parser.add_argument("--log-file", type=Path, help="retain captured serial output")
    parser.add_argument("--reject-missing-autofs", action="store_true",
                        help="fail if systemd reports missing autofs4 before welcome")
    parser.add_argument("--ovmf-code", type=Path)
    parser.add_argument("--ovmf-vars", type=Path, help="copied to a private file before QEMU")
    args = parser.parse_args()
    if not args.iso.is_file():
        parser.error(f"ISO not found: {args.iso}")
    if bool(args.ovmf_code) != bool(args.ovmf_vars):
        parser.error("ovmf-code and ovmf-vars must be supplied together")
    command = ["qemu-system-x86_64", "-machine", "pc,accel=tcg",
               "-m", "2048", "-smp", str(args.smp), "-cdrom", str(args.iso),
               "-boot", "d", "-display", os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                   (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
               "-monitor", "none",
               "-serial", "stdio", "-nic", "none", "-no-reboot",
               "-no-shutdown"]
    firmware = "BIOS"
    temporary = None
    if args.ovmf_code:
        temporary = tempfile.TemporaryDirectory(prefix="axon-ovmf-", dir="/tmp/opencode")
        variables = Path(temporary.name) / "vars.fd"
        shutil.copyfile(args.ovmf_vars, variables)
        command += ["-drive", f"if=pflash,format=raw,readonly=on,file={args.ovmf_code.resolve()}",
                    "-drive", f"if=pflash,format=raw,file={variables}"]
        firmware = "OVMF (Secure Boot not tested)"
    process = subprocess.Popen(command, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, stdin=subprocess.DEVNULL)
    data = bytearray()
    try:
        deadline = time.monotonic() + args.timeout
        with selectors.DefaultSelector() as selector:
            selector.register(process.stdout, selectors.EVENT_READ)
            while True:
                plain = re.sub(rb"\x1b\[[0-?]*[ -/]*[@-~]", b"", data)
                if (b"LINUX_HANDOFF JUMP stub32" in plain and
                        b"kmod:" in plain and b"Welcome to AxonOS" in plain):
                    break
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not selector.select(remaining):
                    raise RuntimeError(f"serial milestones not reached; tail: {bytes(data[-3000:])!r}")
                chunk = os.read(process.stdout.fileno(), 4096)
                if not chunk:
                    raise RuntimeError(f"QEMU exited; serial tail: {bytes(data[-3000:])!r}")
                data.extend(chunk)
        if args.reject_missing_autofs and b"Failed to find module 'autofs4'" in data:
            raise RuntimeError("systemd reported missing autofs4")
        print(f"PASS: {firmware} diskless serial handoff and systemd welcome, smp={args.smp}")
    finally:
        if args.log_file:
            args.log_file.write_bytes(data)
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        process.stdout.close()
        process.stderr.close()
        if temporary:
            temporary.cleanup()


if __name__ == "__main__":
    main()
