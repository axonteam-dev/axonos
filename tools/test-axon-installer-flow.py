#!/usr/bin/env python3
"""Exercise installer orchestration in a throwaway chroot with fake devices.

No real disk or mount is passed to the installer. This is not an integration
test of AxonOS syscalls, filesystem durability, or GRUB.
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
original = (root / "tools/axon-install-disk.sh").read_text()
script = original
if not all(shutil.which(tool) for tool in ("unshare", "chroot", "unsquashfs")):
    raise SystemExit("unshare, chroot and unsquashfs are required")
busybox = subprocess.run(
    ["unsquashfs", "-cat", str(root / "iso/boot/initfs.sfs"), "usr/bin/busybox"],
    check=True, capture_output=True).stdout

mock = r'''#!/bin/sh
name=${0##*/}
echo "$name $*" >> /calls
case "$name" in
    lsblk)
        case "$*" in
            *TYPE*) echo disk ;;
            *MOUNTPOINT*) [ "${TEST_MOUNTED:-0}" = 0 ] || echo /mnt/other ;;
        esac ;;
    mountpoint)
        [ "${TEST_BUSY_TARGET:-0}" = 0 ] || [ "$2" != /mnt/axon-target ] || exit 0
        exit 1 ;;
    blkid)
        [ "${TEST_FS_TYPE:-ext2}" = vfat ] && echo vfat || echo ext2 ;;
    timeout)
        [ "${TEST_DNS_TIMEOUT:-0}" = 0 ] || exit 124
        shift
        exec "$@" ;;
    getent)
        [ "${TEST_DNS_FAIL:-0}" = 0 ] || exit 2
        echo "192.0.2.1 STREAM proxy.example" ;;
    chroot)
        echo "$name $*" >> /calls
        case "$*" in
            *apt-get*update*)
                [ "${TEST_APT_UPDATE_FAIL:-0}" = 0 ] || exit 100 ;;
        esac
        ;;
    mount)
        if [ "$2" = iso9660 ]; then
            [ "${TEST_FAIL_MEDIA:-0}" = 0 ] || exit 1
            mkdir -p "$4/boot"
            if [ "${TEST_NO_KERNEL:-0}" = 0 ]; then
                echo TEST_KERNEL > "$4/boot/axon"
                echo TEST_INITFS > "$4/boot/initfs.sfs"
            fi
        elif [ "$2" = ext2 ]; then
            [ "${TEST_FAIL_TARGET_MOUNT:-0}" = 0 ] || exit 1
        fi ;;
    sfdisk)
        cat > /partition-layout
        ;;
    blockdev)
        [ "${TEST_FAIL_REREAD:-0}" = 0 ] || exit 1
        touch /dev/sda1
        if [ -d /sys/firmware/efi ]; then touch /dev/sda2; fi ;;
    grub-install) [ "${TEST_FAIL_GRUB:-0}" = 0 ] || exit 1 ;;
    umount)
        [ "${TEST_FAIL_TARGET_UMOUNT:-0}" = 0 ] || [ "$1" != /mnt/axon-target ] || exit 1 ;;
    cp) exec /bin/busybox cp "$@" ;;
esac
exit 0
'''

def run_case(envvars):
    with tempfile.TemporaryDirectory(prefix="axon-installer-flow-") as tmp:
        path = Path(tmp)
        for directory in ("bin", "dev", "etc", "usr", "mnt", "boot", "root"):
            (path / directory).mkdir()
        (path / "usr/share/i18n").mkdir(parents=True)
        (path / "usr/share/i18n/SUPPORTED").write_text("en_US.UTF-8 UTF-8\n")
        (path / "usr/sbin").mkdir(parents=True)
        (path / "usr/sbin/policy-rc.d").write_text("#!/bin/sh\nexit 0\n")
        (path / "usr/bin").mkdir(parents=True)
        systemctl = path / "usr/bin/systemctl"
        systemctl.write_text('#!/bin/sh\necho "systemctl $*" >> /calls\n')
        systemctl.chmod(0o755)
        if envvars.get("TEST_UEFI") == "1":
            (path / "sys/firmware/efi").mkdir(parents=True)
        (path / "bin/busybox").write_bytes(busybox)
        (path / "bin/busybox").chmod(0o755)
        for command in ("sh", "mkdir", "chmod", "cat", "touch", "rmdir",
                        "sed", "mv", "rm", "grep", "tr", "cut"):
            (path / "bin" / command).symlink_to("busybox")
        for command in ("cp", "sfdisk", "mkfs.ext2", "mkfs.vfat", "mount", "umount",
                        "grub-install", "blockdev", "mountpoint", "sync", "lsblk",
                         "chroot", "blkid", "getent", "timeout"):
            p = path / "bin" / command
            p.write_text(mock)
            p.chmod(0o755)
        (path / "dev/sda").touch()
        # Test-only substitution lets a regular file stand in for a block disk.
        test_script = script.replace('[ -b "$DISK" ]', '[ -e "$DISK" ]')
        test_script = test_script.replace('[ -b "$ROOT_PART" ]', '[ -e "$ROOT_PART" ]')
        test_script = test_script.replace('[ ! -b "$EFI_PART" ]', '[ ! -e "$EFI_PART" ]')
        (path / "installer").write_text(test_script)
        env = dict(os.environ, PATH="/usr/sbin:/usr/bin:/sbin:/bin", **envvars)
        args = ["unshare", "-Ur", "chroot", str(path), "/bin/sh", "/installer",
                "--disk", "/dev/sda", "--hostname", "test-box"]
        if not envvars.get("TEST_NO_PROXY"):
            args += ["--proxy", "http://proxy.example:8080"]
        args += ["--yes-wipe"]
        result = subprocess.run(
            args,
            env=env, capture_output=True, text=True)
        calls = (path / "calls").read_text().splitlines() if (path / "calls").exists() else []
        cfg = path / "mnt/axon-target/boot/grub/grub.cfg"
        fstab = path / "mnt/axon-target/etc/fstab"
        kernel = path / "mnt/axon-target/boot/axon"
        initfs = path / "mnt/axon-target/boot/initfs.sfs"
        etc = path / "mnt/axon-target/etc"
        environment = etc / "environment"
        proxy_conf = etc / "apt/apt.conf.d/80axon-proxy"
        hostname_file = etc / "hostname"
        hosts_file = etc / "hosts"
        layout = path / "partition-layout"
        return (result, calls, cfg.read_text() if cfg.exists() else "",
                fstab.read_text() if fstab.exists() else "",
                kernel.read_text() if kernel.exists() else "",
                initfs.read_text() if initfs.exists() else "",
                environment.read_text() if environment.exists() else "",
                proxy_conf.read_text() if proxy_conf.exists() else "",
                hostname_file.read_text() if hostname_file.exists() else "",
                hosts_file.read_text() if hosts_file.exists() else "",
                layout.read_text() if layout.exists() else "")

result, calls, cfg, fstab, kernel, initfs, environment, proxy_conf, hostname, hosts, layout = run_case({})
assert result.returncode == 0, (result.stdout, result.stderr, calls)
assert "linux /boot/axon root=/dev/sda1" in cfg
assert "initrd /boot/initfs.sfs" in cfg
assert "/dev/sda1\t/\text2" in fstab
assert kernel == "TEST_KERNEL\n" and initfs == "TEST_INITFS\n"
assert any(line.startswith("grub-install --target=i386-pc ") for line in calls)
assert any("apt-get" in line and "update" in line for line in calls)
assert any("APT::Update::Error-Mode=any" in line and "update" in line for line in calls)
assert any("apt-get" in line and "install locales" in line for line in calls)
assert "systemctl --root=/mnt/axon-target set-default multi-user.target" in calls
assert "http_proxy=http://proxy.example:8080" in environment
assert 'Acquire::http::Proxy "http://proxy.example:8080";' in proxy_conf
assert hostname == "test-box\n" and "127.0.1.1 test-box" in hosts
assert "label: dos" in layout and "start=2048, type=83, bootable" in layout
assert "Copying live AxonOS filesystem; every copied path is printed:" in result.stdout
assert "getent ahostsv4 proxy.example" in calls
assert "-> '/mnt/axon-target/boot/axon'" in result.stdout
assert "-> '/mnt/axon-target/boot/initfs.sfs'" in result.stdout
assert next(i for i, line in enumerate(calls) if line.startswith("mount -t iso9660")) < \
       next(i for i, line in enumerate(calls) if line.startswith("sfdisk "))
assert calls[-1] == "umount /mnt/axon-install-media"

for scenario in ({"TEST_FAIL_MEDIA": "1"}, {"TEST_NO_KERNEL": "1"},
                 {"TEST_BUSY_TARGET": "1"}, {"TEST_MOUNTED": "1"},
                 {"TEST_DNS_FAIL": "1"}, {"TEST_DNS_TIMEOUT": "1"}):
    result, calls, *_ = run_case(scenario)
    assert result.returncode != 0
    assert not any(line.startswith("sfdisk ") for line in calls), calls
    if "TEST_DNS_FAIL" in scenario or "TEST_DNS_TIMEOUT" in scenario:
        assert "no disk changes were made" in result.stderr
        assert not any(line.startswith("mkfs.ext2 ") for line in calls), calls

result, calls, *_ = run_case({"TEST_NO_PROXY": "1", "TEST_DNS_FAIL": "1"})
assert result.returncode != 0 and "getent ahostsv4 deb.debian.org" in calls
assert not any(line.startswith("sfdisk ") for line in calls), calls

result, calls, *_ = run_case({"TEST_FAIL_REREAD": "1"})
assert result.returncode != 0
assert not any(line.startswith("mkfs.ext2 ") for line in calls), calls

result, calls, *_ = run_case({"TEST_APT_UPDATE_FAIL": "1"})
assert result.returncode != 0
assert any("apt-get" in line and " update" in line for line in calls)
assert not any("apt-get" in line and " install " in line for line in calls)
assert "umount /mnt/axon-target" in calls, calls

for scenario in ({"TEST_FAIL_TARGET_MOUNT": "1"}, {"TEST_FAIL_GRUB": "1"}):
    result, calls, *_ = run_case(scenario)
    assert result.returncode != 0 and "Done." not in result.stdout, (
        scenario, result.stdout, result.stderr, calls)
    assert calls[-1] == "umount /mnt/axon-install-media", calls
    target_unmounts = [call for call in calls if call == "umount /mnt/axon-target"]
    assert len(target_unmounts) == (1 if "TEST_FAIL_GRUB" in scenario else 0), calls
result, calls, *_ = run_case({"TEST_FAIL_TARGET_UMOUNT": "1"})
assert result.returncode != 0 and "Done." not in result.stdout
assert calls.count("umount /mnt/axon-target") == 2, calls
assert "umount /mnt/axon-install-media" in calls, calls

result, calls, cfg, fstab, _, _, _, _, _, _, layout = run_case({"TEST_UEFI": "1"})
assert result.returncode == 0, (result.stdout, result.stderr, calls)
assert "root=/dev/sda2" in cfg and "/dev/sda2\t/\text2" in fstab
assert "/dev/sda1\t/boot/efi\tvfat" in fstab
assert any(line.startswith("grub-install --target=x86_64-efi ") for line in calls)
assert "label: gpt" in layout and 'name="AXONEFI"' in layout
assert next(i for i, line in enumerate(calls) if line.startswith("cp -av /boot ")) < \
       next(i for i, line in enumerate(calls) if line.startswith("mount -t vfat "))
print("PASS: isolated installer flow and failure ordering (mock devices)")
