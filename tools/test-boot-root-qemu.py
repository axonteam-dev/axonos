#!/usr/bin/env python3
"""Verify root=/dev/sda1 boots a private ext2 image, never the live init."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import re

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text()
source = source.replace('HERE / "guest.c"', 'HERE / "root-probe.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
pvscsi = "--pvscsi" in sys.argv
if pvscsi:
    sys.argv.remove("--pvscsi")
io_contention = "--io-contention" in sys.argv
if io_contention:
    sys.argv.remove("--io-contention")
dirents = "--dirents" in sys.argv
if dirents:
    sys.argv.remove("--dirents")
private_unlink = "--private-unlink" in sys.argv
if private_unlink:
    sys.argv.remove("--private-unlink")
check_fs = "--check-fs" in sys.argv
if check_fs:
    sys.argv.remove("--check-fs")
open_unlink = "--open-unlink" in sys.argv
if open_unlink:
    sys.argv.remove("--open-unlink")
symlink_probe = "--symlink-probe" in sys.argv
if symlink_probe:
    sys.argv.remove("--symlink-probe")
large_dir = "--large-dir" in sys.argv
if large_dir:
    sys.argv.remove("--large-dir")
sync_probe = "--sync-probe" in sys.argv
if sync_probe:
    sys.argv.remove("--sync-probe")
    source = source.replace(
        'if b"SHARED_LAB PASS\\n" in data:',
        'if b"SHARED_LAB PASS\\n" in data and b"sync: writeback failed" not in data:', 1)
    source = source.replace(
        'if b"SHARED_LAB FAIL " in data:',
        'if b"SHARED_LAB FAIL " in data or b"sync: writeback failed" in data:', 1)
missing = "--missing-root" in sys.argv
if missing:
    sys.argv.remove("--missing-root")
shared_mmap = "--shared-mmap" in sys.argv
if shared_mmap:
    sys.argv.remove("--shared-mmap")
private_mmap = "--private-mmap" in sys.argv
if private_mmap:
    sys.argv.remove("--private-mmap")
coherence = "--shared-mmap-coherence" in sys.argv
if coherence:
    sys.argv.remove("--shared-mmap-coherence")
    shared_mmap = True
if private_mmap and shared_mmap:
    raise SystemExit("--private-mmap and --shared-mmap are separate tests")
if private_mmap:
    shared_mmap = True
expect_unsupported = "--expect-unsupported" in sys.argv
if expect_unsupported:
    sys.argv.remove("--expect-unsupported")
if expect_unsupported and (not shared_mmap or private_mmap or coherence):
    raise SystemExit("--expect-unsupported requires --shared-mmap")
if shared_mmap and missing:
    raise SystemExit("--shared-mmap and --missing-root are separate tests")
if shared_mmap:
    source = source.replace(
        'if b"SHARED_LAB FAIL " in data:',
        'if b"SHARED_LAB FAIL " in data or b"user-pf-fatal:" in data:', 1)
source = source.replace(
    " linux /boot/kernel axon.init=systemd",
    " linux /boot/kernel root=" + ("/dev/sdb1" if missing else "/dev/sda1") +
    " axon.init=systemd", 1)
if missing:
    source = source.replace(
        'if b"SHARED_LAB PASS\\n" in data:',
        'if b"boot: fatal: requested root /dev/sdb1 unavailable" in data:', 1)
anchor = '["qemu-system-x86_64", "-machine",'
assert source.count(anchor) == 1
with tempfile.TemporaryDirectory(prefix="axon-root-guest-", dir="/tmp/opencode") as tmp:
    work = Path(tmp)
    init = work / "diskroot/usr/lib/systemd/systemd"
    init.parent.mkdir(parents=True)
    command = ["cc", "-nostdlib", "-static", "-no-pie", "-O2",
               "-ffreestanding", "-fno-stack-protector", "-fcf-protection=none",
               "-DROOT_PROBE_DISK"]
    if sync_probe:
        command.append("-DROOT_PROBE_SYNC")
    if large_dir:
        command.append("-DROOT_PROBE_LARGE_DIR")
    if symlink_probe:
        command.append("-DROOT_PROBE_SYMLINK")
    if open_unlink:
        command.append("-DROOT_PROBE_OPEN_UNLINK")
    if private_unlink:
        command.append("-DROOT_PROBE_PRIVATE_UNLINK")
    if dirents:
        command.append("-DROOT_PROBE_DIRENTS")
    if io_contention:
        command.append("-DROOT_PROBE_IO_CONTENTION")
    if shared_mmap:
        command.append("-DROOT_PROBE_MMAP")
    if private_mmap:
        command.append("-DROOT_PROBE_MMAP_PRIVATE")
    if coherence:
        command.append("-DROOT_PROBE_MMAP_COHERENCE")
    if expect_unsupported:
        command.append("-DROOT_PROBE_MMAP_GUARD")
    command.extend([str(root / "tools/shared-anon-lab/root-probe.c"), "-o", str(init)])
    subprocess.run(command, check=True)
    if shared_mmap:
        (work / "diskroot/mmap-test").write_bytes(b"abc" + bytes(4093))
    if io_contention:
        (work / "diskroot/io-test").write_bytes(
            b"".join(bytes([i]) * 4096 for i in range(64)))
    if large_dir:
        directory = work / "diskroot/large"
        directory.mkdir()
        for i in range(1500):
            (directory / (f"a{i:04d}" + "x" * 220)).touch()
        (directory / "zz-target").write_text("Z")
    if dirents:
        directory = work / "diskroot/dent-test"
        directory.mkdir()
        for i in range(20):
            (directory / f"f{i:02d}").touch()
        directory = work / "diskroot/longdent"
        directory.mkdir()
        (directory / ("n" * 200)).touch()
        directory = work / "diskroot/crossdent"
        directory.mkdir()
        for i in range(600):
            (directory / f"g{i:03d}").touch()
    partition = work / "partition.img"
    with partition.open("wb") as stream:
        stream.truncate(63 * 1024 * 1024)
    subprocess.run(["mke2fs", "-q", "-F", "-t", "ext2", "-b",
                    "1024" if large_dir else "4096",
                    "-d", str(work / "diskroot"), str(partition)], check=True)
    if large_dir:
        result = subprocess.run(["debugfs", "-R", "stat /large", str(partition)],
                                check=True, text=True, capture_output=True)
        match = re.search(r"\bSize:\s*(\d+)", result.stdout)
        if not match or int(match.group(1)) <= (12 + 256) * 1024:
            raise RuntimeError("large directory did not reach double-indirect blocks")
    disk = work / "disk.img"
    with disk.open("wb") as stream:
        stream.truncate(64 * 1024 * 1024)
    subprocess.run(["sfdisk", "--no-reread", "--no-tell-kernel", str(disk)],
                   input="label: dos\nunit: sectors\n\nstart=2048, type=83\n",
                   text=True, check=True, stdout=subprocess.DEVNULL)
    with disk.open("r+b") as dst, partition.open("rb") as src:
        dst.seek(1024 * 1024)
        shutil.copyfileobj(src, dst)
    if pvscsi:
        devices = ('"-drive", ' + repr(f"file={disk},format=raw,if=none,id=rootdisk") +
                   ', "-device", "pvscsi,id=ctl", "-device", '
                   '"scsi-hd,drive=rootdisk,bus=ctl.0", ')
    else:
        devices = '"-drive", ' + repr(f"file={disk},format=raw,if=ide,index=0") + ', '
    source = source.replace(anchor, '["qemu-system-x86_64", ' +
                            devices + '"-machine",', 1)
    namespace = {"__file__": str(runner), "__name__": "axon_root_guest"}
    exec(compile(source, str(runner), "exec"), namespace)
    outcome = namespace["main"]()
    if outcome == 0 and check_fs:
        with disk.open("rb") as src, partition.open("wb") as dst:
            src.seek(1024 * 1024)
            shutil.copyfileobj(src, dst)
        check = subprocess.run(["e2fsck", "-fn", str(partition)], check=False)
        if check.returncode:
            print(f"e2fsck failed: {check.returncode}")
            outcome = 1
        else:
            print("PASS: e2fsck accepts disposable guest filesystem")
    raise SystemExit(outcome)
