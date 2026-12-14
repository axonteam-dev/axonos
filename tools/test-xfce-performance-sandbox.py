#!/usr/bin/env python3
"""Verify defaults with the staged Debian xfconfd in a read-only Linux sandbox.

Usage: python3 tools/test-xfce-performance-sandbox.py PREPARED_ROOTFS
This is not an AxonOS guest performance benchmark. Requires bubblewrap.
"""
from pathlib import Path
import subprocess
import sys

if len(sys.argv) != 2:
    raise SystemExit(__doc__)
root = Path(sys.argv[1]).resolve()
if not (root / "etc/debian_version").is_file():
    raise SystemExit("expected a prepared Debian root")
for channel, prop in [("xfwm4", "/general/use_compositing"),
                       ("xsettings", "/Gtk/EnableAnimations")]:
    script = '''
set -eu
value=$(xfconf-query -c "$1" -p "$2")
[ "$value" = false ]
xfconf-query -c "$1" -p "$2" --create --type bool --set true
value=$(xfconf-query -c "$1" -p "$2")
[ "$value" = true ]
'''
    command = [
        "bwrap", "--unshare-all", "--die-with-parent", "--uid", "0", "--gid", "0",
        "--ro-bind", str(root), "/", "--proc", "/proc", "--dev", "/dev",
        "--tmpfs", "/tmp", "--tmpfs", "/run", "--tmpfs", "/root",
        "--clearenv", "--setenv", "PATH", "/usr/bin:/bin", "--setenv", "HOME", "/root",
        "--chdir", "/", "/usr/bin/dbus-run-session", "--", "/bin/sh", "-c",
        script, "xfce-perf-test", channel, prop,
    ]
    result = subprocess.run(command, capture_output=True, text=True, timeout=20)
    if result.returncode:
        raise SystemExit(f"{channel} failed:\n{result.stdout}\n{result.stderr}")
    print(f"PASS: {channel}:{prop} defaults to false; user override works")
