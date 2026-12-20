#!/usr/bin/env python3
"""Exercise TUI decisions in a throwaway chroot; no real disks are attached."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "tools/axon-install-tui.sh").read_text()
assert 'BACKEND=/usr/local/sbin/axon-install' in source
assert 'No desktop (console only)' in source
assert 'task-' not in source
busybox = subprocess.run(
    ["unsquashfs", "-cat", str(root / "iso/boot/initfs.sfs"), "usr/bin/busybox"],
    check=True, capture_output=True).stdout
mock_dialog = r'''#!/bin/sh
echo "$*" >> /dialog-calls
case "$*" in
  *--inputbox*)
    count=0
    [ ! -f /input-count ] || read count < /input-count
    count=$((count + 1))
    echo "$count" > /input-count
    [ "$count" != "${CANCEL_INPUT_AT:-0}" ] || exit 1
    case "$count" in
      1) printf '%s\n' "${DISK_INPUT:-/dev/sda}" ;;
      2) printf '%s\n' "${HOST_INPUT:-axon}" ;;
      3) printf '%s\n' "${MIRROR_INPUT:-https://deb.debian.org/debian}" ;;
      4) printf '%s\n' "${PROXY_INPUT:-}" ;;
      5) printf '%s\n' "${PACKAGES_INPUT:-}" ;;
      6) printf '%s\n' "${UNITS_INPUT:-}" ;;
      7) [ "${LAYOUT_INPUT:-guided}" = custom ] && printf '%s\n' "${ROOT_INPUT:-/dev/sda2}" ||
           printf '%s\n' "${CONFIRM:-/dev/sda}" ;;
      8)
        if [ "${LAYOUT_INPUT:-guided}" = custom ] && [ "${TEST_UEFI:-0}" = 1 ]; then
          printf '%s\n' "${EFI_INPUT:-/dev/sda1}"
        elif [ "${LAYOUT_INPUT:-guided}" = custom ]; then
          printf '%s\n' "${CONFIRM_WORD:-INSTALL}"
        else
          printf '%s\n' "${EFI_INPUT:-/dev/sda1}"
        fi ;;
      9) printf '%s\n' "${CONFIRM_WORD:-INSTALL}" ;;
    esac ;;
  *--menu*)
    count=0
    [ ! -f /menu-count ] || read count < /menu-count
    count=$((count + 1))
    echo "$count" > /menu-count
    case "$count" in
      1) printf '%s\n' "${LANGUAGE_INPUT:-en}" ;;
      2) printf '%s\n' "${LAYOUT_INPUT:-guided}" ;;
      3) printf '%s\n' "${LOCALE_INPUT:-en_US.UTF-8}" ;;
      4) printf '%s\n' "${DESKTOP_INPUT:-none}" ;;
      5) printf '%s\n' "${EFI_ACTION_INPUT:-format}" ;;
    esac ;;
  *--checklist*)
    printf '%s\n' "${SERVICE_INPUT:-}" | tr ' ' '\n' ;;
  *--editbox*)
    if [ -n "${MOUNTS_INPUT:-}" ]; then
      file=
      while [ "$#" -gt 0 ]; do
        if [ "$1" = --editbox ]; then shift; file=$1; break; fi
        shift
      done
      printf '%s\n' "$MOUNTS_INPUT" > "$file"
    fi ;;
  *--yesno*) [ "${REJECT:-0}" = 0 ] || exit 1 ;;
esac
exit 0
'''
mock_backend = r'''#!/bin/sh
printf '<%s>\n' "$@" > /backend-calls
while [ "$#" -gt 1 ]; do
    if [ "$1" = --mount-file ]; then cat "$2" > /mount-data; fi
    shift
done
exit "${BACKEND_RESULT:-0}"
'''


def run_case(variables):
    with tempfile.TemporaryDirectory(prefix="axon-tui-", dir="/tmp/opencode") as tmp:
        p = Path(tmp)
        for directory in ("bin", "dev", "tmp", "usr/local/sbin", "usr/share/i18n"):
            (p / directory).mkdir(parents=True)
        if variables.get("TEST_UEFI") == "1":
            (p / "sys/firmware/efi").mkdir(parents=True)
        (p / "usr/share/i18n/SUPPORTED").write_text(
            "en_US.UTF-8 UTF-8\nru_RU.UTF-8 UTF-8\n")
        (p / "bin/busybox").write_bytes(busybox)
        (p / "bin/busybox").chmod(0o755)
        for name in ("sh", "id", "cat", "tr", "sed", "grep", "rm"):
            (p / "bin" / name).symlink_to("busybox")
        mktemp = p / "bin/mktemp"
        mktemp.write_text('#!/bin/sh\n: > /tmp/axon-install-mounts.TEST\n'
                          'printf "%s\\n" /tmp/axon-install-mounts.TEST\n')
        mktemp.chmod(0o755)
        lsblk = p / "bin/lsblk"
        lsblk.write_text('#!/bin/sh\n[ "$1" = -dnro ] && [ "$2" = TYPE ] && echo disk\n')
        lsblk.chmod(0o755)
        for name, text in (("bin/dialog", mock_dialog),
                           ("usr/local/sbin/axon-install", mock_backend)):
            (p / name).write_text(text)
            (p / name).chmod(0o755)
        (p / "dev/sda").touch()
        # Only the disposable copy accepts regular files as mock block devices.
        mock_source = source.replace('[ ! -b "$disk" ]', '[ ! -e "$disk" ]')
        (p / "frontend").write_text(mock_source)
        env = dict(os.environ, PATH="/bin:/usr/local/sbin", **variables)
        result = subprocess.run(["unshare", "-Ur", "chroot", str(p),
                                 "/bin/sh", "/frontend"],
                                env=env, capture_output=True, text=True)
        calls = (p / "backend-calls").read_text() if (p / "backend-calls").exists() else ""
        mount_data = (p / "mount-data").read_text() if (p / "mount-data").exists() else ""
        return result, calls, mount_data


for variables in ({"CANCEL_INPUT_AT": "1"}, {"CONFIRM": "/dev/sdb"},
                  {"REJECT": "1"}, {"DISK_INPUT": "/dev/sda1"},
                  {"CANCEL_INPUT_AT": "2"}):
    result, calls, _ = run_case(variables)
    assert result.returncode != 0 and not calls, (variables, result, calls)
result, calls, _ = run_case({"BACKEND_RESULT": "1"})
assert result.returncode == 1
assert "<--layout>\n<guided>\n" in calls and "<--desktop>\n<none>\n" in calls
assert "<--locale>\n<en_US.UTF-8>\n" in calls
assert "<--mirror>\n<https://deb.debian.org/debian>\n" in calls
result, calls, _ = run_case({})
assert result.returncode == 0
assert "<--desktop>\n<none>\n" in calls and "<--enable-services>\n<>\n" in calls
result, calls, _ = run_case({"PROXY_INPUT": "http://proxy.example:8080",
                             "HOST_INPUT": "workstation",
                             "DESKTOP_INPUT": "xfce",
                             "SERVICE_INPUT": "ssh",
                             "PACKAGES_INPUT": "vim,curl",
                             "UNITS_INPUT": "cups.service"})
assert result.returncode == 0
assert "<--hostname>\n<workstation>\n" in calls
assert "<--desktop>\n<xfce>\n" in calls
assert "<--services>\n<ssh>\n" in calls, calls
assert "<--packages>\n<vim,curl>\n" in calls
assert "<--enable-services>\n<cups.service>\n" in calls
result, calls, mounts = run_case({
    "LAYOUT_INPUT": "custom", "ROOT_INPUT": "/dev/sda2",
    "EFI_INPUT": "/dev/sda1", "MOUNTS_INPUT": "/dev/sda3 /home keep",
    "CONFIRM_WORD": "INSTALL",
})
assert result.returncode == 0, (result.stdout, result.stderr, calls)
assert "<--layout>\n<custom>\n" in calls
assert "<--root-partition>\n</dev/sda2>\n" in calls
assert "<--efi-partition>\n<>\n" in calls
assert mounts.endswith("/dev/sda3 /home keep\n")
result, calls, _ = run_case({
    "TEST_UEFI": "1", "LAYOUT_INPUT": "custom", "ROOT_INPUT": "/dev/sda2",
    "EFI_INPUT": "/dev/sda1", "EFI_ACTION_INPUT": "keep",
    "CONFIRM_WORD": "INSTALL",
})
assert result.returncode == 0, (result.stdout, result.stderr, calls)
assert "<--root-partition>\n</dev/sda2>\n" in calls
assert "<--efi-partition>\n</dev/sda1>\n" in calls
assert "<--efi-format>\n<keep>\n" in calls
assert '"tools/axon-install-tui.sh"' in (root / "tools/initfs-cache.py").read_text()
print("PASS: bilingual install choices, package configuration and safe confirmation")
