#!/usr/bin/env python3
"""Run the installer UI on a disposable diskless guest, cancelling at disk input."""
import argparse
import importlib.util
import os
from pathlib import Path
import selectors
import shutil
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("copy_lab", ROOT / "tools/installer-copy-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)
p = argparse.ArgumentParser(description=__doc__)
p.add_argument("--kernel", required=True, type=Path)
p.add_argument("--rootfs", required=True, type=Path)
p.add_argument("--log", required=True, type=Path)
p.add_argument("--timeout", type=int, default=300)
a = p.parse_args()
if a.log.exists():
    p.error("refusing to overwrite log")
with tempfile.TemporaryDirectory(prefix="axon-tui-smoke-", dir="/tmp/opencode") as tmp:
    work = Path(tmp)
    root = work / "root"
    subprocess.run(["unsquashfs", "-no-progress", "-processors", "2", "-d",
                    str(root), str(a.rootfs.resolve())], check=True, stdout=subprocess.DEVNULL)
    init = root / "usr/lib/systemd/systemd"
    if init.is_symlink() or not init.is_file():
        raise RuntimeError("unexpected init")
    init.unlink()
    init.write_text("""#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin TERM=linux LC_ALL=C
exec </dev/console >/dev/console 2>&1
echo TUI_SMOKE_START
timeout 90 /usr/local/bin/axon-install-tui
rc=$?
echo TUI_SMOKE_EXIT=$rc
""")
    init.chmod(0o755)
    owners = lab.ownership_overrides(root, a.rootfs.resolve(), work / "owners.pseudo")
    boot = work / "iso/boot"
    (boot / "grub").mkdir(parents=True)
    sfs = boot / "initfs.sfs"
    lab.squashfs_create(root, sfs, owners)
    shutil.copyfile(a.kernel, boot / "axon")
    (boot / "grub/grub.cfg").write_text(
        'set timeout=0\nmenuentry "TUI smoke" {\n'
        ' linux /boot/axon axon.init=systemd\n'
        ' initrd /boot/initfs.sfs\n}\n')
    iso = work / "test.iso"
    subprocess.run(["grub-mkrescue", "-o", str(iso), str(work / "iso")],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    monitor = work / "qemu.sock"
    cmd = ["qemu-system-x86_64", "-machine", "pc,accel=tcg,max-ram-below-4g=3G",
           "-m", "4096", "-smp", "1", "-vga", "std", "-cdrom", str(iso),
           "-boot", "d", "-display", "none",
           "-monitor", f"unix:{monitor},server=on,wait=off", "-serial", "stdio",
           "-nic", "none", "-no-reboot"]
    with a.log.open("xb") as log:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT)
        received = bytearray()
        deadline = time.monotonic() + a.timeout
        entered = False
        next_key = None
        key_step = 0
        try:
            with selectors.DefaultSelector() as sel:
                sel.register(proc.stdout, selectors.EVENT_READ)
                while time.monotonic() < deadline:
                    if proc.poll() is not None:
                        break
                    now = time.monotonic()
                    if next_key is not None and now >= next_key:
                        with socket.socket(socket.AF_UNIX) as s:
                            s.settimeout(3)
                            s.connect(str(monitor))
                            s.recv(4096)
                            s.sendall(("sendkey " + ("ret" if key_step == 0 else "esc") + "\n").encode())
                        key_step += 1
                        next_key = now + 10 if key_step == 1 else None
                    for _, _ in sel.select(1):
                        data = os.read(proc.stdout.fileno(), 65536)
                        if not data:
                            break
                        log.write(data)
                        log.flush()
                        received.extend(data)
                    if not entered and b"TUI_SMOKE_START" in received:
                        entered = True
                        next_key = time.monotonic() + 10
                    if b"TUI_SMOKE_EXIT=" in received:
                        break
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
print(f"Log: {a.log}")
if b"TUI_SMOKE_EXIT=" not in received:
    raise SystemExit("TUI smoke did not reach exit")
print("TUI smoke reached exit; inspect log for signals and exit status")
