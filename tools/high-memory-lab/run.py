#!/usr/bin/env python3
"""Verify high user frames in an isolated single-CPU AxonOS guest."""
import argparse
import os
from pathlib import Path
import selectors
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[2]
PASS_MARKER = b"HIGH_MEMORY_TEST_PASS"
HIGH_FRAME_MARKER = b"high-user-lab: first-pa=0x"


def build_image(workdir, kernel, test_fork):
    root = workdir / "root"
    init = root / "usr/lib/systemd/systemd"
    init.parent.mkdir(parents=True)
    command = [
        "cc", "-nostdlib", "-static", "-no-pie", "-O2", "-ffreestanding",
        "-fno-stack-protector", "-fcf-protection=none",
    ]
    if test_fork:
        command.append("-DHIGH_MEMORY_TEST_FORK")
    command.extend([str(ROOT / "tools/high-memory-lab/guest.c"), "-o", str(init)])
    subprocess.run(command, check=True)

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
        'set timeout=0\nmenuentry "high-memory test" {\n'
        ' linux /boot/kernel axon.init=systemd\n'
        ' initrd /boot/initfs.sfs\n}\n'
    )
    image = workdir / "test.iso"
    subprocess.run(
        ["grub-mkrescue", "-o", str(image), str(iso_tree)],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    return image


def run_guest(image, debug_log, timeout):
    command = [
        "qemu-system-x86_64", "-machine", "q35,accel=tcg",
        "-m", "16G", "-smp", "2", "-cdrom", str(image), "-boot", "d",
        "-display", os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
            (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
        "-monitor", "none", "-serial", "stdio",
        "-debugcon", f"file:{debug_log}", "-global", "isa-debugcon.iobase=0xe9",
        "-nic", "none", "-no-reboot", "-no-shutdown",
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
                if PASS_MARKER in log or b"HIGH_MEMORY_TEST_MMAP_FAILED" in log:
                    break
                if b"HIGH_MEMORY_TEST_CORRUPT" in log or b"HIGH_MEMORY_TEST_NOT_ZERO" in log:
                    break
                if (b"HIGH_MEMORY_TEST_FORK_FAILED" in log or
                        b"HIGH_MEMORY_TEST_CHILD_FAILED" in log or
                        b"HIGH_MEMORY_TEST_PARENT_CORRUPT" in log):
                    break
                if process.poll() is not None:
                    break
    finally:
        if process.poll() is None:
            process.terminate()
        process.wait(timeout=10)
        process.stdout.close()

    if PASS_MARKER not in log:
        raise RuntimeError("guest test did not pass:\n" + log[-12000:].decode(errors="replace"))
    if b"AP boot disabled" not in log:
        raise RuntimeError("guest did not confirm that secondary CPUs were disabled")
    # qemu_debug_printf writes to COM1 on this kernel; some boot diagnostics
    # also use the debug port, so accept either capture.
    trace = bytes(log) + debug_log.read_bytes()
    if HIGH_FRAME_MARKER not in trace:
        memory_lines = [
            line for line in log.decode(errors="replace").splitlines()
            if "pmm:" in line or "high-user" in line or "bootmem:" in line
        ]
        raise RuntimeError(
            "guest passed but did not report allocating a high user frame:\n"
            + "\n".join(memory_lines)
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", required=True, type=Path)
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--fork", action="store_true", help="also test copy-on-write")
    args = parser.parse_args()
    if not args.kernel.is_file() or args.timeout < 1:
        parser.error("kernel must exist and timeout must be positive")

    with tempfile.TemporaryDirectory(prefix="axon-high-memory-", dir="/tmp/opencode") as tmp:
        workdir = Path(tmp)
        image = build_image(workdir, args.kernel, args.fork)
        run_guest(image, workdir / "debug.log", args.timeout)

    suffix = " and fork/COW" if args.fork else ""
    print(f"PASS: 1152 MiB verified with high frames{suffix}; AP boot disabled")


if __name__ == "__main__":
    main()
