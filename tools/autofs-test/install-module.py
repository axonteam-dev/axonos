#!/usr/bin/env python3
"""Install the AxonOS registration module into an explicitly staged rootfs."""
import argparse
from pathlib import Path
import re
import shutil

ROOT = Path(__file__).resolve().parents[2]


def install(root, module):
    root = root.resolve()
    header = (ROOT / "inc/axonos.h").read_text()
    version = re.search(r'#define OS_VERSION "([^"]+)"', header)[1]
    name = re.search(r'#define OS_NAME "([^"]+)"', header)[1]
    release = f"{version}-{name}"

    def inside(path):
        target = (root / path).resolve()
        if not target.is_relative_to(root):
            raise ValueError(f"path escapes staged root: {path}")
        return target

    relative = "kernel/fs/autofs/autofs4.ko"
    target = inside(f"lib/modules/{release}/{relative}")
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists() and target.read_bytes() != module.read_bytes():
        raise ValueError(f"refusing to overwrite a different module: {target}")
    if not target.exists():
        shutil.copyfile(module, target)
        target.chmod(0o644)

    def add_line(path, line):
        path = inside(path)
        text = path.read_text() if path.exists() else ""
        if line not in text.splitlines():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text + ("" if not text or text.endswith("\n") else "\n") + line + "\n")

    add_line(f"lib/modules/{release}/modules.dep", f"{relative}:")
    add_line(f"lib/modules/{release}/modules.order", relative)
    builtin = inside(f"lib/modules/{release}/modules.builtin")
    if not builtin.exists():
        builtin.touch()  # autofs4 is NOT declared built in
    add_line("etc/modules", f"/lib/modules/{release}/{relative}")
    return target


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("root", type=Path)
    p.add_argument("module", type=Path)
    a = p.parse_args()
    if not a.root.is_dir() or not a.module.is_file():
        p.error("staged root and module must exist")
    print(f"Installed {install(a.root, a.module)}")
