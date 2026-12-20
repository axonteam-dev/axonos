#!/usr/bin/env python3
"""The disposable headless fixture must preserve shared and core files."""
import importlib.util
from pathlib import Path
import tempfile

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("copy_lab", root / "tools/installer-copy-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)
with tempfile.TemporaryDirectory(prefix="axon-headless-fixture-", dir="/tmp/opencode") as tmp:
    tree = Path(tmp)
    info = tree / "var/lib/dpkg/info"
    info.mkdir(parents=True)
    (tree / "usr/lib").mkdir(parents=True)
    (tree / "usr/bin").mkdir()
    (tree / "lib").symlink_to("usr/lib")
    (tree / "usr/lib/gui.so").write_text("gui")
    (tree / "usr/lib/shared.so").write_text("shared")
    (tree / "usr/lib/libglib.so").write_text("core")
    (tree / "usr/bin/Xorg").write_text("xserver")
    (tree / "etc/X11").mkdir(parents=True)
    (tree / "etc/X11/custom.conf").write_text("unowned desktop config")
    (info / "xserver-xorg-core.list").write_text(
        "/usr/bin/Xorg\n/lib/gui.so\n/lib/shared.so\n")
    (info / "systemd.list").write_text("/usr/lib/shared.so\n")
    (info / "libglib2.0-0t64.list").write_text("/usr/lib/libglib.so\n")
    (tree / "var/lib/dpkg/status").write_text(
        "Package: xserver-xorg-core\nStatus: install ok installed\n\n"
        "Package: systemd\nStatus: install ok installed\n")
    lab.strip_desktop(tree)
    assert not (tree / "usr/bin/Xorg").exists()
    assert not (tree / "etc/X11").exists()
    assert not (tree / "usr/lib/gui.so").exists()
    assert (tree / "usr/lib/shared.so").read_text() == "shared"
    assert (tree / "usr/lib/libglib.so").read_text() == "core"
    assert not (info / "xserver-xorg-core.list").exists()
    assert "Package: xserver-xorg-core" not in (tree / "var/lib/dpkg/status").read_text()
    assert "Package: systemd" in (tree / "var/lib/dpkg/status").read_text()
print("PASS: headless fixture removes GUI-owned files, retains shared and core files")
