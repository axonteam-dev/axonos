#!/usr/bin/env python3
"""Exercise TUI decisions in a throwaway chroot; no real disks are attached."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "tools/axon-install-tui.sh").read_text()
assert source.count('[ -b "$disk" ]') == 1
assert source.count('[ ! -b "$disk" ]') == 1
assert 'BACKEND=/usr/local/sbin/axon-install' in source
assert 'Installer disabled: persistent disk installation is not yet verified.' in (
    root / "tools/axon-install-disk.sh").read_text()
busybox = subprocess.run(
    ["unsquashfs", "-cat", str(root / "iso/boot/initfs.sfs"), "usr/bin/busybox"],
    check=True, capture_output=True).stdout
mock_dialog = r'''#!/bin/sh
echo "$*" >> /dialog-calls
case "$*" in
  *--menu*) [ "${CANCEL_MENU:-0}" = 0 ] || exit 1; echo "${CHOICE:-/dev/sda}" ;;
  *--inputbox*) echo "${CONFIRM:-/dev/sda}" ;;
  *--yesno*) [ "${REJECT:-0}" = 0 ] || exit 1 ;;
esac
exit 0
'''
mock_backend = r'''#!/bin/sh
echo "$*" >> /backend-calls
exit "${BACKEND_RESULT:-0}"
'''


def run_case(variables):
    with tempfile.TemporaryDirectory(prefix="axon-tui-", dir="/tmp/opencode") as tmp:
        p = Path(tmp)
        for directory in ("bin", "dev", "usr/local/sbin"):
            (p / directory).mkdir(parents=True)
        (p / "bin/busybox").write_bytes(busybox)
        (p / "bin/busybox").chmod(0o755)
        for name in ("sh", "id"):
            (p / "bin" / name).symlink_to("busybox")
        for name, text in (("bin/dialog", mock_dialog),
                           ("usr/local/sbin/axon-install", mock_backend)):
            (p / name).write_text(text)
            (p / name).chmod(0o755)
        (p / "dev/sda").touch()
        # Only the disposable copy accepts regular files as mock block devices.
        mock_source = source.replace('[ -b "$disk" ]', '[ -e "$disk" ]')
        mock_source = mock_source.replace('[ ! -b "$disk" ]', '[ ! -e "$disk" ]')
        (p / "frontend").write_text(mock_source)
        env = dict(os.environ, PATH="/bin:/usr/local/sbin", **variables)
        result = subprocess.run(["unshare", "-Ur", "chroot", str(p),
                                 "/bin/sh", "/frontend"],
                                env=env, capture_output=True, text=True)
        calls = (p / "backend-calls").read_text() if (p / "backend-calls").exists() else ""
        return result, calls


for variables in ({"CANCEL_MENU": "1"}, {"CONFIRM": "/dev/sdb"},
                  {"REJECT": "1"}, {"CHOICE": "/dev/sda1"}):
    result, calls = run_case(variables)
    assert result.returncode != 0 and not calls, (variables, result, calls)
result, calls = run_case({"BACKEND_RESULT": "1"})
assert result.returncode == 1 and calls == "--disk /dev/sda --yes-wipe\n"
result, calls = run_case({})
assert result.returncode == 0 and calls == "--disk /dev/sda --yes-wipe\n"
assert '"tools/axon-install-tui.sh"' in (root / "tools/initfs-cache.py").read_text()
print("PASS: TUI confirmation, cancellation and backend status (mock devices)")
