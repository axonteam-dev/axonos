#!/usr/bin/env python3
"""Boot a host-populated disposable ext2 root to diagnose installed systemd."""
import argparse
import importlib.util
import os
from pathlib import Path
import re
import selectors
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("copy_lab", ROOT / "tools/installer-copy-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)


def ldconfig_succeeded(exit_code, output):
    """ldconfig can return 0 after skipping every unreadable library."""
    return exit_code == 0 and b"cannot mmap file" not in output.lower()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel", required=True, type=Path)
    p.add_argument("--rootfs", type=Path, default=ROOT / "build/axonos.sfs")
    p.add_argument("--log", required=True, type=Path)
    p.add_argument("--timeout", type=int, default=600)
    p.add_argument("--ldconfig-probe", action="store_true",
                   help="run ldconfig directly instead of starting systemd (diagnostic)")
    p.add_argument("--ldconfig-x-probe", action="store_true",
                   help="direct ldconfig probe with the service's -X option")
    p.add_argument("--trace-ldconfig", action="store_true",
                   help="print verbose ldconfig output during the systemd boot")
    p.add_argument("--trace-ldconfig-tty", action="store_true",
                   help="diagnose service startup with direct console output")
    p.add_argument("--quiet-ldconfig", action="store_true",
                   help="diagnose journal output by discarding only ldconfig output")
    p.add_argument("--journal-flood-probe", action="store_true",
                   help="replace ldconfig in a private fixture with a journal stream probe")
    p.add_argument("--journal-flood-null", action="store_true",
                   help="run the same stream probe with output sent to /dev/null")
    p.add_argument("--trace-journald", action="store_true",
                   help="send journald's own debug messages directly to the console")
    p.add_argument("--journal-storage-none", action="store_true",
                   help="diagnose journald without journal-file writes (test only)")
    p.add_argument("--journal-watchdog-off", action="store_true",
                   help="disable journald watchdog only in the private diagnostic root")
    p.add_argument("--trace-journal-kernel", action="store_true",
                   help="enable bounded journald syscall logging in a supporting kernel")
    args = p.parse_args()
    if args.ldconfig_x_probe:
        args.ldconfig_probe = True
    if args.trace_ldconfig_tty:
        args.trace_ldconfig = True
    if args.journal_flood_null:
        args.journal_flood_probe = True
    if sum(bool(x) for x in (args.quiet_ldconfig, args.trace_ldconfig,
                             args.ldconfig_probe, args.journal_flood_probe)) > 1:
        p.error("choose only one diagnostic service mode")
    if not args.kernel.is_file() or not args.rootfs.is_file() or args.timeout < 1:
        p.error("kernel and rootfs must exist and timeout must be positive")
    with tempfile.TemporaryDirectory(prefix="axon-systemd-smoke-", dir="/tmp/opencode") as tmp:
        work = Path(tmp)
        root = work / "root"
        subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                        "-d", str(root), str(args.rootfs.resolve())], check=True,
                       stdout=subprocess.DEVNULL)
        lab.strip_desktop(root)
        if args.journal_storage_none:
            config = root / "etc/systemd/journald.conf.d/99-axon-storage-test.conf"
            config.parent.mkdir(parents=True, exist_ok=True)
            config.write_text("[Journal]\nStorage=none\n")
        if args.trace_journald or args.journal_watchdog_off:
            dropin = root / "etc/systemd/system/systemd-journald.service.d/99-axon-trace.conf"
            dropin.parent.mkdir(parents=True, exist_ok=True)
            dropin.write_text("[Service]\n"
                + ("StandardOutput=tty\nStandardError=tty\n"
                   "TTYPath=/dev/console\nEnvironment=SYSTEMD_LOG_LEVEL=debug\n"
                   "Environment=SYSTEMD_LOG_TARGET=console\n" if args.trace_journald else "")
                + ("WatchdogSec=0\n" if args.journal_watchdog_off else ""))
        if args.trace_ldconfig:
            dropin = root / "etc/systemd/system/ldconfig.service.d/90-axon-trace.conf"
            dropin.parent.mkdir(parents=True, exist_ok=True)
            dropin.write_text(
                "[Service]\nExecStart=\n"
                "ExecStart=/bin/sh -c 'echo LDCONFIG_SERVICE_EXEC >/dev/console; exec /sbin/ldconfig -X -v'\n"
                + ("StandardOutput=tty\nStandardError=tty\nTTYPath=/dev/console\n"
                   if args.trace_ldconfig_tty else
                   "StandardOutput=journal+console\nStandardError=journal+console\n"))
        elif args.quiet_ldconfig:
            dropin = root / "etc/systemd/system/ldconfig.service.d/90-axon-trace.conf"
            dropin.parent.mkdir(parents=True, exist_ok=True)
            dropin.write_text("[Service]\nStandardOutput=null\nStandardError=null\n")
        elif args.journal_flood_probe:
            probe = root / "usr/local/bin/axon-journal-flood-probe"
            probe.parent.mkdir(parents=True, exist_ok=True)
            probe.write_text(
                "#!/bin/sh\n"
                "echo JOURNAL_FLOOD_START >/dev/console\n"
                "(\n"
                "  sleep 30\n"
                "  echo JOURNAL_FLOOD_OBSERVER_BEGIN\n"
                "  /usr/bin/busybox ps\n"
                "  echo JOURNAL_KERNEL_TRACE_BEGIN\n"
                "  /usr/bin/dmesg --syslog > /tmp/axon-klog-probe 2>/dev/console\n"
                "  echo \"JOURNAL_DMESG_RC=$?\"\n"
                "  /usr/bin/busybox wc -c /tmp/axon-klog-probe\n"
                "  /usr/bin/busybox grep 'journald-' /tmp/axon-klog-probe | /usr/bin/busybox tail -n 100\n"
                "  echo JOURNAL_KERNEL_TRACE_END\n"
                "  echo JOURNAL_FLOOD_OBSERVER_END\n"
                ") >/dev/console 2>&1 &\n"
                "i=0\n"
                "while [ \"$i\" -lt 300 ]; do\n"
                "  echo 'axon journal probe 0123456789 0123456789 0123456789 0123456789 0123456789'\n"
                "  i=$((i + 1))\n"
                "  if [ $((i % 32)) -eq 0 ]; then echo \"JOURNAL_FLOOD_PROGRESS=$i\" >/dev/console; fi\n"
                "done\n"
                "echo JOURNAL_FLOOD_DONE >/dev/console\n")
            probe.chmod(0o755)
            dropin = root / "etc/systemd/system/ldconfig.service.d/90-axon-trace.conf"
            dropin.parent.mkdir(parents=True, exist_ok=True)
            dropin.write_text(
                "[Service]\nExecStart=\nExecStart=/usr/local/bin/axon-journal-flood-probe\n"
                + ("StandardOutput=null\nStandardError=null\n" if args.journal_flood_null
                   else "StandardOutput=journal\nStandardError=journal\n"))
        owners = lab.ownership_overrides(root, args.rootfs.resolve(), work / "owners.pseudo")
        if args.ldconfig_probe:
            init = root / "usr/lib/systemd/systemd"
            if not init.is_file() or init.is_symlink():
                raise RuntimeError("unexpected init in disposable extracted root")
            init.write_text(
                "#!/bin/sh\n"
                "export PATH=/usr/sbin:/usr/bin:/sbin:/bin LC_ALL=C\n"
                "exec </dev/console >/dev/console 2>&1\n"
                "echo LDCONFIG_LAB START\n"
                + ("/sbin/ldconfig -X -v\n" if args.ldconfig_x_probe
                   else "/sbin/ldconfig -v\n") +
                "rc=$?\n"
                "echo LDCONFIG_LAB EXIT=$rc\n")
            init.chmod(0o755)
        (root / "etc/fstab").write_text(
            "/dev/sda1 / ext2 defaults 0 1\n"
            "proc /proc proc defaults 0 0\nsysfs /sys sysfs defaults 0 0\n"
            "tmpfs /run tmpfs mode=0755,nosuid,nodev 0 0\n"
            "tmpfs /tmp tmpfs mode=1777,nosuid,nodev 0 0\n")
        partition = work / "partition.img"
        with partition.open("xb") as f:
            f.truncate(2048 * 1024 * 1024)
        # All extracted host-user files appear as uid/gid 0 inside this private
        # user namespace. Restore source non-root owners below using debugfs.
        subprocess.run(["unshare", "-Ur", "mke2fs", "-q", "-F", "-t", "ext2",
                        "-b", "4096", "-d", str(root), str(partition)],
                       check=True)
        for line in owners.read_text().splitlines():
            path, op, _mode, uid, gid = line.split()
            if op != "m":
                raise RuntimeError("unexpected ownership override")
            for field, value in (("uid", uid), ("gid", gid)):
                subprocess.run(["debugfs", "-w", "-R",
                                f"set_inode_field /{path} {field} {value}",
                                str(partition)], check=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        disk = work / "disk.img"
        with disk.open("xb") as f:
            f.truncate(2049 * 1024 * 1024)
        subprocess.run(["sfdisk", "--no-reread", "--no-tell-kernel", str(disk)],
                       input="label: dos\nunit: sectors\n\nstart=2048, type=83\n",
                       text=True, check=True, stdout=subprocess.DEVNULL)
        with partition.open("rb") as src, disk.open("r+b") as dst:
            dst.seek(1024 * 1024)
            for block in iter(lambda: src.read(1024 * 1024), b""):
                if block == bytes(len(block)):
                    dst.seek(len(block), os.SEEK_CUR)
                else:
                    dst.write(block)
        boot = work / "iso/boot"
        (boot / "grub").mkdir(parents=True)
        shutil.copyfile(args.kernel, boot / "axon")
        shutil.copyfile(args.rootfs, boot / "initfs.sfs")
        (boot / "grub/grub.cfg").write_text(
            'set timeout=0\nmenuentry "Disposable ext2 systemd smoke" {\n'
            ' linux /boot/axon root=/dev/sda1 axon.init=systemd systemd.show_status=true'
            + (' journal.trace=1' if args.trace_journal_kernel else '') + '\n'
            ' initrd /boot/initfs.sfs\n}\n')
        iso = work / "test.iso"
        subprocess.run(["grub-mkrescue", "-o", str(iso), str(work / "iso")],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        display = os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                                 os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")
                                 else "none")
        proc = subprocess.Popen(
            ["qemu-system-x86_64", "-name", "AxonOS systemd smoke - disposable disk",
             "-machine", "pc,accel=tcg", "-m", "3072", "-smp", "1",
             "-vga", "vmware", "-device", "ich9-ahci,id=ahci",
             "-drive", f"file={disk},if=none,id=disk,format=raw",
             "-device", "ide-hd,drive=disk,bus=ahci.0",
             "-cdrom", str(iso), "-boot", "d", "-display", display,
             "-monitor", "none", "-serial", "stdio", "-nic", "none",
             "-no-reboot", "-no-shutdown"],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        data = bytearray()
        outcome = "timeout"
        try:
            deadline = time.monotonic() + args.timeout
            with selectors.DefaultSelector() as sel, args.log.open("wb") as log:
                sel.register(proc.stdout, selectors.EVENT_READ)
                while time.monotonic() < deadline:
                    if not sel.select(deadline - time.monotonic()):
                        break
                    chunk = os.read(proc.stdout.fileno(), 65536)
                    if not chunk:
                        outcome = "QEMU exited"
                        break
                    log.write(chunk)
                    log.flush()
                    data.extend(chunk)
                    if args.ldconfig_probe:
                        match = re.search(rb"LDCONFIG_LAB EXIT=(\d+)", data)
                        if match:
                            outcome = ("ldconfig succeeded" if
                                       ldconfig_succeeded(int(match.group(1)), data)
                                       else "ldconfig failed or skipped libraries")
                            break
                    if args.journal_flood_probe and b"JOURNAL_FLOOD_DONE" in data:
                        outcome = "journal flood completed"
                        break
                    if re.search(rb"Reached target[^\r\n]*multi-user\.target", data):
                        outcome = "multi-user.target reached"
                        break
                    if b"user-pf-fatal:" in data:
                        outcome = "fatal userspace page fault"
                        break
        finally:
            if proc.poll() is None:
                proc.terminate()
            proc.wait(timeout=10)
            proc.stdout.close()
        if outcome == "QEMU exited":
            outcome = f"QEMU exited (status {proc.returncode})"
        print("Outcome:", outcome)
        print("Log:", args.log)
        print("NOTE: host-populated disposable root; not an installation or durability test.")
        return 0 if outcome in ("multi-user.target reached", "ldconfig succeeded",
                                "journal flood completed") else 1


if __name__ == "__main__":
    raise SystemExit(main())
