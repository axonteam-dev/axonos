#!/usr/bin/env python3
"""Build a no-disk compatibility test using the real Debian installer initrd."""
import argparse
import gzip
import hashlib
from pathlib import Path
import shutil
import subprocess

EXPECTED_ISO = "3770c7a54890f7574a68a8b402e553806a81d6bccfb379554caad3a9a857931e"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--debian-iso", required=True, type=Path)
    parser.add_argument("--kernel", required=True, type=Path)
    parser.add_argument("--output-dir", required=True, type=Path,
                        help="new directory; never an existing installation")
    parser.add_argument("--axon-devfs-adapter", action="store_true",
                        help="test-only: use Axon devfs/pts; not udev or hotplug support")
    args = parser.parse_args()
    if not args.debian_iso.is_file() or not args.kernel.is_file():
        parser.error("the ISO and kernel must exist")
    with args.debian_iso.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    if digest != EXPECTED_ISO:
        parser.error("ISO fingerprint differs from the locally examined Debian 13.8 image")
    # Do not reuse or delete an existing directory, even on failure.
    args.output_dir.mkdir(parents=False, exist_ok=False)
    out = args.output_dir.resolve()
    initrd = out / "debian-initrd.gz"
    subprocess.run(["xorriso", "-osirrox", "on", "-indev", str(args.debian_iso.resolve()),
                    "-extract", "/install.amd/initrd.gz", str(initrd)], check=True)
    root = out / "root"
    root.mkdir()
    with gzip.open(initrd, "rb") as compressed:
        proc = subprocess.Popen(
            ["cpio", "-idmu", "--no-absolute-filenames", "--no-preserve-owner",
             "--quiet", "-f", "dev/*"], cwd=root, stdin=subprocess.PIPE)
        try:
            shutil.copyfileobj(compressed, proc.stdin)
            proc.stdin.close()
            status = proc.wait()
        except BaseException:
            proc.kill()
            proc.wait()
            raise
        if status:
            raise RuntimeError(f"cpio extraction failed: {status}")
    if not (root / "init").is_file() or not (root / "usr/bin/main-menu").is_file():
        raise RuntimeError("original Debian init or main-menu is missing")
    # Enable xtrace in the separately exec'd udev startup shell. Only its
    # shebang changes; no installer commands are skipped or replaced.
    udev_start = root / "usr/lib/debian-installer/start-udev"
    udev_source = udev_start.read_text()
    if not udev_source.startswith("#!/bin/sh -e\n"):
        raise RuntimeError("unexpected Debian start-udev script")
    udev_source = udev_source.replace("#!/bin/sh -e\n", "#!/bin/sh -ex\n", 1)
    if args.axon_devfs_adapter:
        trigger = "udevadm trigger --action=add"
        settle = "udevadm settle || true"
        devpts = "mount -t devpts -o noexec,nosuid,gid=5,mode=0620 devpts /dev/pts"
        if any(udev_source.count(command) != 1 for command in (trigger, settle, devpts)):
            raise RuntimeError("unexpected Debian udev trigger/settle/devpts commands")
        udev_source = udev_source.replace(
            trigger, 'echo "AXON_DI_DEVFS_ADAPTER: udev trigger skipped"', 1)
        udev_source = udev_source.replace(
            settle, 'echo "AXON_DI_DEVFS_ADAPTER: udev settle skipped"', 1)
        udev_source = udev_source.replace(
            devpts, 'echo "AXON_DI_DEVFS_ADAPTER: use existing /dev/pts"', 1)
    udev_start.write_text(udev_source)
    # AxonOS selects this init path. The original Debian /init remains intact;
    # start-udev differs only by its tracing option above.
    wrapper = root / "usr/lib/systemd/systemd"
    wrapper.parent.mkdir(parents=True, exist_ok=True)
    if wrapper.exists() or wrapper.is_symlink():
        raise RuntimeError("refusing to overwrite an existing init executable")
    wrapper.write_text(
        "#!/bin/sh\n"
        # Debian's init-debug enables shell tracing without changing /init.
        "export PATH=/usr/sbin:/usr/bin:/sbin:/bin TERM=linux HOME=/root BOOT_DEBUG=2\n"
        "exec </dev/tty1 >/dev/tty1 2>&1\n"
        "echo AXON_FULL_DI_START\n"
        "exec /init\n"
    )
    wrapper.chmod(0o755)
    boot = out / "iso/boot"
    (boot / "grub").mkdir(parents=True)
    shutil.copyfile(args.kernel, boot / "axonos.elf")
    (boot / "grub/grub.cfg").write_text(
        "set timeout=0\ninsmod all_video\nset gfxmode=1024x768x32\n"
        "set gfxpayload=keep\n"
        'menuentry "Debian installer backend compatibility test - no disk" {\n'
        " multiboot2 /boot/axonos.elf axon.init=systemd\n"
        " module2 /boot/initfs.sfs initfs\n}\n"
    )
    subprocess.run(["mksquashfs", str(root), str(boot / "initfs.sfs"), "-noappend",
                    "-comp", "gzip", "-processors", "2", "-all-root", "-no-xattrs"],
                   check=True)
    image = out / "debian-full-test.iso"
    subprocess.run(["grub-mkrescue", "-o", str(image), str(out / "iso")], check=True)
    print(f"Built {image}; compatibility test only, not an AxonOS installer.")


if __name__ == "__main__":
    main()
