#!/usr/bin/env python3
"""Reproduce the installer's copy phase on a newly created disposable disk."""
import argparse
import os
from pathlib import Path
import re
import selectors
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
DESKTOP_PREFIXES = (
    "x11-", "xserver-", "xfonts-", "xinit", "xauth", "xkb-", "xfce",
    "xfdesktop", "xfwm", "xfconf", "libxf", "libx11", "libxcb", "libxau",
    "libxaw", "libxcomposite", "libxcursor", "libxcvt", "libxdamage",
    "libxdmcp", "libxext", "libxfixes", "libxfont", "libxft", "libxi",
    "libxkb", "libxklavier", "libxmu", "libxpm", "libxpresent", "libxrandr",
    "libxrender", "libxres", "libxshmfence", "libxt", "libxxf86",
    "libgtk", "libgdk", "libcairo", "libpango", "librsvg", "libvte",
    "libwnck", "libgarcon", "libexo", "libfm-", "libfm4", "libthunarx",
    "libice", "libsm6", "libimlib", "libfontenc", "libdisplay-info",
    "libcolord", "libcloudproviders", "libpixman",
    "libatk", "libatspi", "at-spi", "libkeybinder", "libstartup-notification",
    "libdbusmenu", "libnotify", "libobrender", "libobt", "libgl",
    "libegl", "libgbm", "libepoxy", "libvulkan", "libwayland", "libdrm",
    "mesa-", "adwaita-", "hicolor-", "dconf-", "libdconf",
)
DESKTOP_EXACT = {
    "openbox", "pcmanfm", "tint2", "thunar", "thunar-data", "exo-utils",
    "dbus-x11", "desktop-file-utils", "gtk-update-icon-cache",
    "gsettings-desktop-schemas", "lxmenu-data",
}
# libglib is a dependency of core system components, not just the desktop.
DESKTOP_KEEP = {"libglib2.0-0t64", "libxml2", "libxxhash0"}


def ownership_overrides(root, source, output):
    """Recreate source numeric ownership after unprivileged unsquashfs."""
    listing = subprocess.check_output(["unsquashfs", "-lln", str(source)], text=True)
    lines = []
    root_real = root.resolve()
    for line in listing.splitlines():
        fields = line.split(maxsplit=5)
        if len(fields) != 6 or "/" not in fields[1]:
            raise RuntimeError(f"unrecognised squashfs listing: {line!r}")
        uid, gid = (int(value) for value in fields[1].split("/", 1))
        if uid == 0 and gid == 0:
            continue
        name = fields[5]
        if fields[0].startswith("l"):
            raise RuntimeError("non-root symlink ownership requires a different fixture builder")
        if not name.startswith("squashfs-root/"):
            raise RuntimeError(f"unexpected squashfs entry: {name!r}")
        path = Path(name[len("squashfs-root/"):])
        if not path.parts or ".." in path.parts or any(ch.isspace() or ch in "\\#'\"" for ch in str(path)):
            raise RuntimeError(f"unsupported owner override path: {path!s}")
        entry = root / path
        if not entry.parent.resolve().is_relative_to(root_real):
            raise RuntimeError(f"owner override escapes temporary root: {path!s}")
        if not entry.exists():
            continue  # The headless fixture deliberately removed this entry.
        mode = entry.lstat().st_mode & 0o7777
        lines.append(f"{path} m {mode:04o} {uid} {gid}")
    output.write_text("\n".join(lines) + ("\n" if lines else ""))
    return output


def squashfs_create(source, output, owners):
    subprocess.run(["mksquashfs", str(source), str(output), "-noappend",
                    "-comp", "gzip", "-processors", "2", "-all-root",
                    "-pseudo-override", "-pf", str(owners)],
                   check=True, stdout=subprocess.DEVNULL)


def strip_desktop(root):
    """Prune exclusively owned GUI package files from an isolated root copy."""
    info = root / "var/lib/dpkg/info"
    selected, retained = set(), set()
    packages = set()
    root_real = root.resolve()
    for manifest in info.glob("*.list"):
        package = manifest.name[:-5].split(":", 1)[0]
        desktop = package not in DESKTOP_KEEP and (
            package in DESKTOP_EXACT or package.startswith(DESKTOP_PREFIXES))
        if desktop:
            packages.add(package)
        dest = selected if desktop else retained
        for line in manifest.read_text(errors="surrogateescape").splitlines():
            path = Path(line.lstrip("/"))
            if line.startswith("/") and path.parts and ".." not in path.parts:
                entry = root / path
                parent = entry.parent.resolve()
                if not parent.is_relative_to(root_real):
                    raise RuntimeError(f"package path escapes temporary root: {path}")
                dest.add(parent / entry.name)
    if not packages:
        raise RuntimeError("no desktop package manifests found; refusing incomplete test")
    removed = 0
    for entry in selected - retained:
        if entry.is_symlink() or entry.is_file():
            entry.unlink()
            removed += 1
    # Also remove the X11-only trees, including unowned configuration files.
    # The caller supplies only the freshly extracted temporary test root.
    for relative in ("etc/X11", "usr/lib/xorg", "usr/share/X11"):
        entry = root / relative
        if not entry.parent.resolve().is_relative_to(root_real):
            raise RuntimeError(f"desktop path escapes temporary root: {relative}")
        if entry.is_symlink():
            entry.unlink()
        elif entry.is_dir():
            shutil.rmtree(entry)
    # This file is created by the AxonOS build rather than owned by a package.
    xinitrc = root / "root/.xinitrc"
    if xinitrc.is_symlink() or xinitrc.is_file():
        xinitrc.unlink()
        removed += 1
    # Do not advertise removed packages as installed in this test fixture.
    # This is not a dpkg transaction: maintainer scripts are not executed.
    status = root / "var/lib/dpkg/status"
    if status.is_symlink() or not status.is_file():
        raise RuntimeError("unexpected dpkg status in temporary root")
    paragraphs = status.read_text().split("\n\n")
    kept = []
    for paragraph in paragraphs:
        name = next((line[9:] for line in paragraph.splitlines()
                     if line.startswith("Package: ")), None)
        if name not in packages:
            kept.append(paragraph)
    status.write_text("\n\n".join(kept))
    for entry in info.iterdir():
        package = entry.name.rsplit(".", 1)[0].split(":", 1)[0]
        if package in packages and (entry.is_symlink() or entry.is_file()):
            entry.unlink()
    print(f"Headless fixture: pruned {removed} files from {len(packages)} GUI packages",
          flush=True)


WRAPPER = r'''#!/bin/sh
export PATH=/usr/sbin:/usr/bin:/sbin:/bin LC_ALL=C
exec </dev/console >/dev/console 2>&1
echo COPY_LAB START
cp -a /copy-lab-original-systemd /usr/lib/systemd/systemd || {
    echo COPY_LAB SETUP_FAIL restore; exit 1; }
mkdir -p /mnt/axon-target || { echo COPY_LAB SETUP_FAIL mkdir; exit 1; }
mount -t ext2 /dev/sda /mnt/axon-target || {
    echo COPY_LAB SETUP_FAIL mount; exit 1; }
for dir in dev proc run sys tmp mnt media cdrom; do
    mkdir -p "/mnt/axon-target/$dir" || { echo COPY_LAB SETUP_FAIL dirs; exit 1; }
    chmod 0755 "/mnt/axon-target/$dir" || { echo COPY_LAB SETUP_FAIL chmod; exit 1; }
done
chmod 1777 /mnt/axon-target/tmp || { echo COPY_LAB SETUP_FAIL tmp; exit 1; }
stat -c 'COPY_LAB STAT dev=%d ino=%i links=%h type=%F path=%n' \
    /etc /etc/X11 /etc/X11/Xresources || true
for dir in bin boot etc home lib lib64 opt root sbin srv usr var; do
    [ -e "/$dir" ] || continue
    echo "COPY_LAB START=$dir"
    if cp -av "/$dir" /mnt/axon-target/ >/dev/null; then
        echo "COPY_LAB DONE=$dir"
    else
        rc=$?
        echo "COPY_LAB FAIL=$dir EXIT=$rc"
        exit "$rc"
    fi
done
echo COPY_LAB PASS
'''


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel", required=True, type=Path)
    p.add_argument("--rootfs", type=Path, default=ROOT / "build/axonos.sfs")
    p.add_argument("--log", required=True, type=Path)
    p.add_argument("--timeout", type=int, default=2400)
    p.add_argument("--boot-timeout", type=int, default=900,
                   help="maximum host seconds per diagnostic disk boot (default: 900)")
    p.add_argument("--grub-test", action="store_true",
                   help="also install BIOS GRUB on the disposable image")
    p.add_argument("--boot-test", action="store_true",
                   help="also attempt a clean poweroff and boot the disposable disk")
    p.add_argument("--without-desktop", action="store_true",
                   help="prune GUI packages from a temporary root copy (test only)")
    args = p.parse_args()
    if args.boot_test:
        args.grub_test = True
    if (not args.kernel.is_file() or not args.rootfs.is_file() or
            args.timeout < 1 or args.boot_timeout < 1):
        p.error("kernel and rootfs must exist and timeouts must be positive")
    with tempfile.TemporaryDirectory(prefix="axon-copy-lab-", dir="/tmp/opencode") as tmp:
        work = Path(tmp)
        root = work / "root"
        subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                        "-d", str(root), str(args.rootfs.resolve())], check=True,
                       stdout=subprocess.DEVNULL)
        target_rootfs = args.rootfs
        if args.without_desktop:
            strip_desktop(root)
        owners = ownership_overrides(root, args.rootfs.resolve(), work / "owners.pseudo")
        if args.without_desktop:
            target_rootfs = work / "headless.sfs"
            squashfs_create(root, target_rootfs, owners)
        init = root / "usr/lib/systemd/systemd"
        if not init.is_file() or init.is_symlink():
            raise RuntimeError("unexpected init in disposable extracted root")
        shutil.copy2(init, root / "copy-lab-original-systemd")
        wrapper = WRAPPER
        if args.grub_test:
            wrapper = wrapper.replace("mount -t ext2 /dev/sda /mnt/axon-target",
                                      "mount -t ext2 /dev/sda1 /mnt/axon-target")
            if args.boot_test:
                wrapper = wrapper.replace(
                    "for dir in bin boot etc home lib lib64 opt root sbin srv usr var; do\n",
                    'mkdir -p /mnt/copy-media || exit 1\n'
                    'mount -t iso9660 -o ro /dev/sr0 /mnt/copy-media || '
                    '{ echo COPY_LAB SETUP_FAIL media; exit 1; }\n'
                    '[ -r /mnt/copy-media/boot/orig.sfs ] || '
                    '{ echo COPY_LAB SETUP_FAIL bootfile; exit 1; }\n'
                    'for dir in bin boot etc home lib lib64 opt root sbin srv usr var; do\n')
                wrapper = wrapper.replace(
                    "echo COPY_LAB PASS\n",
                    'echo COPY_LAB BOOTFILES_START\n'
                    'cp -a /mnt/copy-media/boot/axon /mnt/axon-target/boot/axon && '
                    'cp -a /mnt/copy-media/boot/orig.sfs /mnt/axon-target/boot/initfs.sfs || '
                    '{ echo COPY_LAB FAIL=bootfiles; exit 1; }\n'
                    'cat > /mnt/axon-target/boot/grub/grub.cfg <<\'BOOTCFG\'\n'
                    'set default=0\nset timeout=0\ninsmod ext2\n'
                    'menuentry "AxonOS disposable disk" {\n'
                    ' linux /boot/axon root=/dev/sda1 axon.init=systemd '
                    'systemd.show_status=true\n initrd /boot/initfs.sfs\n}\n'
                    'BOOTCFG\n'
                    'sync /mnt/axon-target || { echo COPY_LAB FAIL=fsync; exit 1; }\n'
                    'umount /mnt/axon-target || { echo COPY_LAB FAIL=umount; exit 1; }\n'
                    'sync /dev/sda || { echo COPY_LAB FAIL=flush; exit 1; }\n'
                    'umount /mnt/copy-media || { echo COPY_LAB FAIL=media_umount; exit 1; }\n'
                    'echo COPY_LAB POWERING_OFF\n'
                    '/bin/busybox poweroff -f\n'
                    'echo COPY_LAB FAIL=poweroff_returned\n')
            wrapper = wrapper.replace(
                "echo COPY_LAB BOOTFILES_START\n" if args.boot_test else "echo COPY_LAB PASS\n",
                'echo COPY_LAB GRUB_START\n'
                'if grub-install --target=i386-pc --boot-directory=/mnt/axon-target/boot '
                '--recheck /dev/sda; then\n'
                '    echo COPY_LAB GRUB_DONE\n'
                'else\n'
                '    rc=$?; echo "COPY_LAB FAIL=grub EXIT=$rc"; exit "$rc"\n'
                'fi\n'
                + ("echo COPY_LAB BOOTFILES_START\n" if args.boot_test
                   else "echo COPY_LAB PASS\n"))
        init.write_text(wrapper)
        init.chmod(0o755)
        boot = work / "iso/boot"
        (boot / "grub").mkdir(parents=True)
        shutil.copyfile(args.kernel, boot / "axon")
        if args.boot_test:
            # Keep the ISO name within 8.3: AxonOS isofs does not expose
            # Rock Ridge names and the fixture must not depend on them.
            shutil.copyfile(target_rootfs, boot / "orig.sfs")
        squashfs_create(root, boot / "initfs.sfs", owners)
        (boot / "grub/grub.cfg").write_text(
            'set timeout=0\nmenuentry "Disposable Axon copy test" {\n'
            ' linux /boot/axon axon.init=systemd\n initrd /boot/initfs.sfs\n}\n')
        iso = work / "test.iso"
        subprocess.run(["grub-mkrescue", "-o", str(iso), str(work / "iso")],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        disk = work / "disposable.img"
        with disk.open("xb") as f:
            f.truncate(4 * 1024**3)
        if args.grub_test:
            subprocess.run(["sfdisk", "--no-reread", "--no-tell-kernel", str(disk)],
                           input="label: dos\nunit: sectors\n\nstart=2048, type=83, bootable\n",
                           text=True, check=True, stdout=subprocess.DEVNULL)
            subprocess.run(["mke2fs", "-q", "-t", "ext2", "-b", "4096", "-F",
                            "-E", "offset=1048576", str(disk), "1048320"], check=True)
        else:
            subprocess.run(["mke2fs", "-q", "-t", "ext2", "-b", "4096", "-F", str(disk)],
                           check=True)
        display = os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                                 os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")
                                 else "none")
        command = ["qemu-system-x86_64", "-name", "AxonOS copy lab - disposable disk",
                   "-machine", "pc,accel=tcg", "-m", "3072", "-smp", "1",
                   "-vga", "vmware", "-device", "ich9-ahci,id=ahci",
                   "-drive", f"file={disk},if=none,id=disk,format=raw",
                   "-device", "ide-hd,drive=disk,bus=ahci.0",
                   "-cdrom", str(iso), "-boot", "d", "-display", display,
                   "-monitor", "none", "-serial", "stdio", "-nic", "none",
                   "-no-reboot", "-no-shutdown"]
        if args.boot_test:
            command.remove("-no-shutdown")
        proc = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        data = bytearray()
        phase_starts = {}
        phase_durations = {}
        observed_events = set()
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
                        outcome = ("guest powered off" if args.boot_test and
                                   b"COPY_LAB POWERING_OFF" in data
                                   else "QEMU exited")
                        break
                    log.write(chunk)
                    log.flush()
                    data.extend(chunk)
                    for event in re.finditer(rb"COPY_LAB (START|DONE)=([^\s]+)", data):
                        if event.start() in observed_events:
                            continue
                        observed_events.add(event.start())
                        kind, name = (part.decode("ascii", "replace")
                                      for part in event.groups())
                        if kind == "START":
                            phase_starts[name] = time.monotonic()
                        elif name in phase_starts:
                            phase_durations[name] = time.monotonic() - phase_starts[name]
                    if b"COPY_LAB PASS" in data:
                        outcome = "copy complete (not a durability test)"
                        break
                    if b"COPY_LAB FAIL=" in data or b"COPY_LAB SETUP_FAIL" in data:
                        outcome = "copy failed"
                        break
        finally:
            if outcome == "guest powered off":
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.terminate()
                    proc.wait(timeout=10)
            else:
                if proc.poll() is None:
                    proc.terminate()
                proc.wait(timeout=10)
            proc.stdout.close()
        if outcome == "guest powered off" and proc.returncode != 0:
            outcome = f"QEMU exited with status {proc.returncode}"
        print("Outcome:", outcome)
        for name, duration in phase_durations.items():
            print(f"Copy {name}: {duration:.1f}s (host wall time)")
        print("\n".join(line for line in data.decode(errors="replace").splitlines()
                        if "COPY_LAB" in line))
        if outcome == "guest powered off":
            # Inspect the partition after the guest's explicit sync and poweroff.
            partition = work / "partition.img"
            with disk.open("rb") as src, partition.open("wb") as dst:
                src.seek(1048576)
                while True:
                    block = src.read(1024 * 1024)
                    if not block:
                        break
                    if block == bytes(len(block)):
                        dst.seek(len(block), os.SEEK_CUR)
                    else:
                        dst.write(block)
                dst.truncate()
            check = subprocess.run(["e2fsck", "-fn", str(partition)],
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   text=True)
            print("Post-poweroff e2fsck exit:", check.returncode)
            print(check.stdout)
            if check.returncode != 0:
                return 1
            for attempt in (1, 2):
                boot_log = args.log.with_name(args.log.stem + f"-boot-{attempt}.log")
                boot_cmd = [item for item in command]
                cd_pos = boot_cmd.index("-cdrom")
                del boot_cmd[cd_pos:cd_pos + 2]
                boot_cmd[boot_cmd.index("-boot") + 1] = "c"
                guest = subprocess.Popen(boot_cmd, stdin=subprocess.DEVNULL,
                                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                boot_data = bytearray()
                reached = False
                try:
                    deadline = time.monotonic() + args.boot_timeout
                    with selectors.DefaultSelector() as sel, boot_log.open("wb") as log:
                        sel.register(guest.stdout, selectors.EVENT_READ)
                        while time.monotonic() < deadline:
                            if not sel.select(deadline - time.monotonic()):
                                break
                            chunk = os.read(guest.stdout.fileno(), 65536)
                            if not chunk:
                                break
                            log.write(chunk)
                            log.flush()
                            boot_data.extend(chunk)
                            if (b"boot: disk root /dev/sda1 mounted as /" in boot_data and
                                    re.search(rb"Reached target[^\r\n]*multi-user\.target",
                                              boot_data)):
                                reached = True
                                break
                finally:
                    if guest.poll() is None:
                        guest.terminate()
                    guest.wait(timeout=10)
                    guest.stdout.close()
                print(f"Boot {attempt}: {'multi-user.target reached' if reached else 'not verified'}")
                if not reached:
                    return 1
            print("NOTE: boot tests stop QEMU after multi-user.target; login and clean shutdown are not tested.")
            return 0
        return 0 if outcome.startswith("copy complete") else 1


if __name__ == "__main__":
    raise SystemExit(main())
