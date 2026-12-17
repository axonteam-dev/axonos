#!/usr/bin/env python3
"""Fingerprint the inputs used to prepare the Debian initfs archive."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PREPARATION_FILES = (
    "tools/build-glibc-iso.sh",
    "tools/initfs-cache.py",
    "tools/prepare-xfce-services.sh",
    "tools/prepare-xfce-assets.sh",
    "tools/prepare-xfce-caches.sh",
    "tools/prepare-xfce-desktop.py",
    "tools/prepare-xfce-performance.py",
    "tools/patch-xfce-xinitrc.py",
    "tools/patch-fbdev-drv.py",
    "tools/axon-install-disk.sh",
    "tools/axon-install-tui.sh",
    "tools/ax-xfce-check.sh",
    "tools/autofs-test/install-module.py",
)


def update_field(digest, value):
    encoded = os.fsencode(str(value))
    digest.update(len(encoded).to_bytes(8, "little"))
    digest.update(encoded)


def file_digest(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def fingerprint_tree(root):
    """Track names, metadata and symlink targets without following symlinks."""
    digest = hashlib.sha256()

    def report_error(error):
        raise error

    def add_entry(path):
        info = path.lstat()
        update_field(digest, path.relative_to(root))
        for value in (info.st_mode, info.st_uid, info.st_gid, info.st_size,
                      info.st_mtime_ns, info.st_ctime_ns, info.st_dev,
                      info.st_ino, info.st_nlink):
            update_field(digest, value)
        if stat.S_ISLNK(info.st_mode):
            update_field(digest, os.readlink(path))

    add_entry(root)
    for current, directories, files in os.walk(root, followlinks=False, onerror=report_error):
        directories.sort()
        files.sort()
        for name in directories + files:
            add_entry(Path(current) / name)
    return digest.hexdigest()


def input_fingerprint(rootfs, source_sfs, kernel_build):
    digest = hashlib.sha256()
    update_field(digest, "axonos-initfs-cache-v1")
    update_field(digest, rootfs.resolve())
    update_field(digest, fingerprint_tree(rootfs))
    update_field(digest, file_digest(source_sfs))

    for relative in PREPARATION_FILES:
        update_field(digest, relative)
        update_field(digest, file_digest(ROOT / relative))

    config = (kernel_build / "include/config/auto.conf").read_text().splitlines()
    module_enabled = "AUTOFS_FS=m" in config
    update_field(digest, "autofs-module" if module_enabled else "autofs-builtin-or-disabled")
    if module_enabled:
        update_field(digest, file_digest(kernel_build / "modules/autofs4.ko"))

    # A new packer can produce a different archive even with identical inputs.
    packer = shutil.which("mksquashfs")
    if not packer:
        raise FileNotFoundError("mksquashfs")
    info = Path(packer).resolve().stat()
    for value in (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns):
        update_field(digest, value)
    return digest.hexdigest()


def cache_matches(manifest, archive, key):
    try:
        record = json.loads(manifest.read_text())
        return (record.get("key") == key and
                record.get("archive_sha256") == file_digest(archive))
    except (OSError, ValueError, AttributeError):
        return False


def write_manifest(manifest, archive, key):
    record = {"key": key, "archive_sha256": file_digest(archive)}
    manifest.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix=".initfs-cache-", dir=manifest.parent)
    try:
        with os.fdopen(fd, "w") as stream:
            json.dump(record, stream, sort_keys=True)
            stream.write("\n")
        os.replace(temporary, manifest)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    subcommands = parser.add_subparsers(dest="command", required=True)
    fingerprint = subcommands.add_parser("fingerprint")
    fingerprint.add_argument("rootfs", type=Path)
    fingerprint.add_argument("source_sfs", type=Path)
    fingerprint.add_argument("kernel_build", type=Path)
    for name in ("check", "record"):
        command = subcommands.add_parser(name)
        command.add_argument("manifest", type=Path)
        command.add_argument("archive", type=Path)
        command.add_argument("key")
    args = parser.parse_args()

    if args.command == "fingerprint":
        print(input_fingerprint(args.rootfs, args.source_sfs, args.kernel_build))
    elif args.command == "check":
        return 0 if cache_matches(args.manifest, args.archive, args.key) else 1
    else:
        write_manifest(args.manifest, args.archive, args.key)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
