#!/usr/bin/env python3
"""Exercise initfs cache invalidation and the ISO fast path."""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("initfs_cache", ROOT / "tools/initfs-cache.py")
cache = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cache)


def write_executable(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content)
    path.chmod(0o755)


with tempfile.TemporaryDirectory(prefix="axon-initfs-cache-", dir="/tmp/opencode") as tmp:
    directory = Path(tmp)
    rootfs = directory / "rootfs"
    (rootfs / "etc").mkdir(parents=True)
    (rootfs / "etc/debian_version").write_text("13\n")
    (rootfs / "file").write_text("first")
    (rootfs / "link").symlink_to("file")
    baseline = cache.fingerprint_tree(rootfs)

    # Size and mtime can be preserved by tools; ctime still detects a rewrite.
    original = (rootfs / "file").stat()
    (rootfs / "file").write_text("other")
    os.utime(rootfs / "file", ns=(original.st_atime_ns, original.st_mtime_ns))
    assert cache.fingerprint_tree(rootfs) != baseline
    baseline = cache.fingerprint_tree(rootfs)
    (rootfs / "link").unlink()
    (rootfs / "link").symlink_to("etc")
    assert cache.fingerprint_tree(rootfs) != baseline

    archive = directory / "test.sfs"
    manifest = directory / "test.sfs.cache.json"
    archive.write_bytes(b"archive")
    cache.write_manifest(manifest, archive, "key")
    assert cache.cache_matches(manifest, archive, "key")
    assert not cache.cache_matches(manifest, archive, "other")
    archive.write_bytes(b"corrupt")
    assert not cache.cache_matches(manifest, archive, "key")
    manifest.write_text("{bad json")
    assert not cache.cache_matches(manifest, archive, "key")

    # Exercise the actual shell fast path with a private root and fake tools.
    project = directory / "project"
    tools = project / "tools"
    tools.mkdir(parents=True)
    for relative in cache.PREPARATION_FILES:
        destination = project / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        if relative in ("tools/build-glibc-iso.sh", "tools/initfs-cache.py"):
            shutil.copyfile(ROOT / relative, destination)
        else:
            destination.write_text("# test input\n")
    image_builder = tools / "linux-boot-lab/build-image.py"
    image_builder.parent.mkdir(parents=True)
    image_builder.write_text(
        "from pathlib import Path\nimport sys\nPath(sys.argv[-1]).write_bytes(b'linux')\n"
    )
    (project / "iso/boot/grub").mkdir(parents=True)
    (project / "iso/boot/grub/grub.cfg").write_text("menuentry test {}\n")
    source_sfs = project / "iso/boot/initfs.sfs"
    source_sfs.write_bytes(b"source")
    build = project / "build"
    (build / "include/config").mkdir(parents=True)
    (build / "include/config/auto.conf").write_text("# AUTOFS_FS is not set\n")
    kernel = build / "axonos.elf"
    kernel.write_bytes(b"kernel-one")
    output = build / "axonos.iso"
    packed = build / "axonos.sfs"
    packed.write_bytes(b"cached archive")
    cache_file = build / "axonos.sfs.cache.json"

    fakebin = directory / "bin"
    fakebin.mkdir()
    for name in ("unshare", "chroot", "unsquashfs", "mksquashfs", "strings"):
        write_executable(fakebin / name, "#!/bin/sh\nexit 77\n")
    write_executable(
        fakebin / "grub-mkrescue",
        '#!/bin/sh\nset -eu\n[ "$1" = -o ]\ncat "$3/boot/axonos.elf" > "$2"\n',
    )
    env = dict(os.environ, PATH=f"{fakebin}:{os.environ['PATH']}", GLIBC_ROOTFS=str(rootfs))
    helper = tools / "initfs-cache.py"

    def fingerprint():
        return subprocess.run(
            ["python3", str(helper), "fingerprint", str(rootfs), str(source_sfs), str(build)],
            check=True, capture_output=True, text=True, env=env,
        ).stdout.strip()

    key = fingerprint()
    subprocess.run(
        ["python3", str(helper), "record", str(cache_file), str(packed), key],
        check=True, env=env,
    )
    archive_time = packed.stat().st_mtime_ns
    script = tools / "build-glibc-iso.sh"
    for contents in (b"kernel-one", b"kernel-two"):
        kernel.write_bytes(contents)
        result = subprocess.run(
            ["bash", str(script), str(output), str(kernel)],
            check=True, capture_output=True, text=True, env=env,
        )
        assert "reusing unchanged initfs" in result.stdout
        assert output.read_bytes() == contents
        assert packed.stat().st_mtime_ns == archive_time

    assert fingerprint() == key  # Rebuilding only the kernel does not change initfs.
    source_sfs.write_bytes(b"modified source")
    assert fingerprint() != key
    source_sfs.write_bytes(b"source")
    assert fingerprint() == key
    (tools / "prepare-xfce-performance.py").write_text("# changed preparation\n")
    assert fingerprint() != key
    (tools / "prepare-xfce-performance.py").write_text("# test input\n")
    assert fingerprint() == key

    (build / "include/config/auto.conf").write_text("AUTOFS_FS=m\n")
    (build / "modules").mkdir()
    module = build / "modules/autofs4.ko"
    module.write_bytes(b"module one")
    module_key = fingerprint()
    assert module_key != key
    module.write_bytes(b"module two")
    assert fingerprint() != module_key

print("PASS: initfs cache validation and kernel-only ISO rebuild")
