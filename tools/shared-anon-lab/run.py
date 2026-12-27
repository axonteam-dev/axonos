#!/usr/bin/env python3
"""Boot one disposable AxonOS VM with a tiny shared mmap init."""
import argparse
import os
from pathlib import Path
import selectors
import shutil
import socket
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
    parser.add_argument("--screenshot", type=Path,
                        help="periodically capture the guest VGA screen as PNG")
    args = parser.parse_args()
    if not args.kernel.is_file() or args.timeout < 1 or args.cpus < 1 or args.cpus > 16:
        parser.error("kernel must exist, timeout must be positive and cpus must be 1..16")
    if args.screenshot and not shutil.which("ffmpeg"):
        parser.error("--screenshot requires ffmpeg to convert QEMU's PPM screendump to PNG")
    with tempfile.TemporaryDirectory(prefix="axon-shared-lab-", dir="/tmp/opencode") as tmp:
        out = Path(tmp)
        root = out / "root"
        subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                        "-d", str(root), str(ROOT / "build/axonos.sfs")],
                       check=True, stdout=subprocess.DEVNULL)
        init = root / "usr/lib/systemd/systemd"
        init.parent.mkdir(parents=True, exist_ok=True)
        if init.is_symlink() or init.exists():
            init.unlink()
        subprocess.run(["cc", "-nostdlib", "-static", "-no-pie", "-O2",
                        "-ffreestanding", "-fno-stack-protector", "-fcf-protection=none",
                        "-Wall", "-Wextra", "-Werror", str(HERE / "guest.c"),
                        "-o", str(init)], check=True)
        init.chmod(0o755)
        boot = out / "iso/boot"
        (boot / "grub").mkdir(parents=True)
        subprocess.run(["mksquashfs", str(root), str(boot / "initfs.sfs"),
                        "-noappend", "-comp", "gzip", "-processors", "1"],
                       check=True, stdout=subprocess.DEVNULL)
        shutil.copyfile(args.kernel, boot / "kernel")
        (boot / "grub/grub.cfg").write_text(
            'set timeout=0\nmenuentry "shared anon lab" {\n'
            ' linux /boot/kernel axon.init=systemd\n'
            ' initrd /boot/initfs.sfs\n}\n')
        subprocess.run(["grub-mkrescue", "-o", str(out / "test.iso"), str(out / "iso")],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        monitor_path = out / "monitor.sock"
        screenshot_path = args.screenshot.resolve() if args.screenshot else None
        raw_screenshot_path = out / "screenshot.ppm"
        if screenshot_path:
            screenshot_path.parent.mkdir(parents=True, exist_ok=True)
            screenshot_path.unlink(missing_ok=True)
        proc = subprocess.Popen(
            ["qemu-system-x86_64", "-machine", "q35,accel=tcg", "-m", "2048",
             "-smp", str(args.cpus), "-vga", args.vga,
             "-cdrom", str(out / "test.iso"), "-boot", "d",
             "-display", os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                 (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
             "-monitor", f"unix:{monitor_path},server=on,wait=off", "-serial", "stdio",
             "-nic", "none", "-no-reboot", "-no-shutdown"],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

        def capture_screenshot():
            if not screenshot_path or proc.poll() is not None or not monitor_path.exists():
                return False
            try:
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as monitor:
                    monitor.settimeout(2)
                    monitor.connect(str(monitor_path))
                    greeting = bytearray()
                    while b"(qemu) " not in greeting:
                        chunk = monitor.recv(1024)
                        if not chunk:
                            return False
                        greeting.extend(chunk)
                    monitor.sendall(f"screendump {raw_screenshot_path}\n".encode())
                    response = bytearray()
                    while b"(qemu) " not in response:
                        chunk = monitor.recv(1024)
                        if not chunk:
                            break
                        response.extend(chunk)
                    if b"Error" in response:
                        return False
                if not raw_screenshot_path.is_file():
                    return False
                subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-i",
                                str(raw_screenshot_path), "-frames:v", "1",
                                str(screenshot_path)], check=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                return screenshot_path.is_file()
            except OSError:
                return False

        data = bytearray()
        outcome = "timeout"
        screenshot_time = time.monotonic()
        try:
            deadline = time.monotonic() + args.timeout
            with selectors.DefaultSelector() as selector:
                selector.register(proc.stdout, selectors.EVENT_READ)
                while True:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        break
                    wait_for = remaining
                    if screenshot_path:
                        wait_for = min(wait_for, max(0, screenshot_time - time.monotonic()))
                    if not selector.select(wait_for):
                        if time.monotonic() >= screenshot_time:
                            captured = capture_screenshot()
                            screenshot_time = time.monotonic() + (1 if captured else 0.1)
                        continue
                    chunk = os.read(proc.stdout.fileno(), 65536)
                    if not chunk:
                        outcome = "QEMU exited"
                        break
                    data.extend(chunk)
                    if b"SHARED_LAB PASS\n" in data:
                        capture_screenshot()
                        outcome = "pass"
                        break
                    if b"SHARED_LAB FAIL " in data:
                        capture_screenshot()
                        outcome = "guest failure"
                        break
                    now = time.monotonic()
                    if screenshot_path and now >= screenshot_time:
                        captured = capture_screenshot()
                        screenshot_time = now + (1 if captured else 0.1)
        finally:
            capture_screenshot()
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
        if screenshot_path:
            print(f"Screenshot: {screenshot_path if screenshot_path.is_file() else 'not captured'}")
        if outcome != "pass":
            print("Serial tail:\n" + text[-6000:])
            return 1
        return 0


if __name__ == "__main__":
    sys.exit(main())
