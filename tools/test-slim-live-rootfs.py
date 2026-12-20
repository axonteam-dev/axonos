#!/usr/bin/env python3
"""Verify console-only rootfs slimming with a disposable Debian tree."""
from pathlib import Path
import os
import subprocess
import tempfile

TOOLS = Path(__file__).resolve().parent
SCRIPT = TOOLS / "slim-live-rootfs.sh"

with tempfile.TemporaryDirectory(prefix="axon-slim-") as tmp:
    base = Path(tmp)
    root = base / "root"
    (root / "etc").mkdir(parents=True)
    (root / "etc/debian_version").write_text("13\n")
    (root / "etc/xdg/xfce4").mkdir(parents=True)
    (root / "var/lib/dpkg").mkdir(parents=True)
    (root / "var/lib/dpkg/status").write_text(
        "Package: task-xfce-desktop\n"
        "Status: install ok installed\n\n"
        "Package: xfce4-session\n"
        "Status: install ok installed\n\n"
        "Package: xserver-xorg-core\n"
        "Status: install ok installed\n\n"
        "Package: xkb-data\n"
        "Status: install ok installed\n\n"
        "Package: libfreetype6\n"
        "Status: install ok installed\n\n"
        "Package: locales\n"
        "Status: install ok installed\n"
    )
    required = (
        "usr/bin/apt-get", "usr/bin/dpkg", "usr/bin/dialog",
        "usr/lib/systemd/systemd", "usr/lib/systemd/systemd-udevd",
        "usr/lib/systemd/system/systemd-udev-trigger.service", "usr/sbin/grub-install",
        "usr/sbin/mke2fs", "usr/sbin/fdisk", "usr/sbin/sfdisk",
        "usr/sbin/mkfs.vfat", "usr/sbin/locale-gen",
        "usr/share/i18n/SUPPORTED", "usr/share/fonts/console.psf",
    )
    for relative in required:
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.touch()
    (root / "usr/share/i18n/SUPPORTED").write_text("en_US.UTF-8 UTF-8\n")
    (root / "usr/share/xfce4").mkdir(parents=True)
    (root / "usr/share/X11").mkdir(parents=True)
    (root / "usr/local/bin").mkdir(parents=True)
    (root / "usr/local/bin/ax-xfce-check").touch()
    (root / "usr/share/doc/keyboard-configuration").mkdir(parents=True)
    (root / "usr/share/doc/keyboard-configuration/xorg.lst").symlink_to(
        "../../X11/xkb/rules/xorg.lst")
    (root / "usr/share/fonts/truetype").mkdir(parents=True)
    (root / "usr/share/consolefonts").mkdir(parents=True)
    (root / "usr/share/consolefonts/Uni2.psf").touch()
    (root / "usr/sbin/policy-rc.d").write_text("#!/bin/sh\nexit 0\n")

    bindir = base / "bin"
    bindir.mkdir()
    log = base / "apt.log"
    unshare = bindir / "unshare"
    unshare.write_text(
        "#!/bin/sh\n"
        "printf '%s\\n' \"$*\" >> \"$MOCK_APT_LOG\"\n"
        "exit \"${MOCK_APT_STATUS:-0}\"\n"
    )
    unshare.chmod(0o755)
    env = dict(os.environ, PATH=f"{bindir}:{os.environ['PATH']}",
               MOCK_APT_LOG=str(log))

    result = subprocess.run(
        ["bash", str(SCRIPT), str(root)],
        env=env, capture_output=True, text=True,
    )
    assert result.returncode == 0, (result.stdout, result.stderr)
    calls = log.read_text()
    assert "purge" in calls
    for package in ("task-xfce-desktop", "xfce4-session", "xserver-xorg-core"):
        assert package in calls, calls
    purge = next(line for line in calls.splitlines() if " purge " in line)
    assert "xkb-data" not in purge
    assert "libfreetype6" not in purge
    assert "autoremove" in calls and "clean" in calls
    install = next(line for line in calls.splitlines() if " install " in line)
    assert " udev " in f" {install} ", install
    assert not (root / "usr/share/xfce4").exists()
    assert not (root / "usr/share/X11").exists()
    assert not (root / "usr/local/bin/ax-xfce-check").exists()
    assert not (root / "etc/xdg/xfce4").exists()
    assert not (root / "usr/share/doc/keyboard-configuration/xorg.lst").exists()
    assert not (root / "usr/share/fonts/truetype").exists()
    assert (root / "usr/share/consolefonts/Uni2.psf").exists()
    assert (root / "usr/sbin/policy-rc.d").read_text() == "#!/bin/sh\nexit 0\n"

    # A successful mock apt command must not hide a missing network daemon.
    (root / "usr/lib/systemd/systemd-udevd").unlink()
    result = subprocess.run(
        ["bash", str(SCRIPT), str(root)],
        env=env, capture_output=True, text=True,
    )
    assert result.returncode != 0 and "systemd-udevd" in result.stderr
    assert (root / "usr/sbin/policy-rc.d").read_text() == "#!/bin/sh\nexit 0\n"

print("PASS: console-only rootfs slimming and policy restoration")
