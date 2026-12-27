#!/usr/bin/env python3
"""Package the existing ISO tree and kernel without modifying the initrd."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

if len(sys.argv) != 4:
    raise SystemExit("usage: assemble-iso.py ISO_DIR KERNEL OUTPUT")
tree, kernel, output = (Path(arg).resolve() for arg in sys.argv[1:])
initrd = tree / "boot/initfs.sfs"
for path in (initrd, kernel, tree / "boot/grub/grub.cfg"):
    if not path.is_file():
        raise SystemExit(f"assemble-iso: missing {path}")
output.parent.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix=".axon-iso-", dir=output.parent) as tmp:
    tmp = Path(tmp)
    staged = tmp / "iso"
    def ignore(directory, names):
        if Path(directory) == tree / "boot":
            return [name for name in names if name == "initfs.sfs.pre-twm"]
        return []
    shutil.copytree(tree, staged, symlinks=True, ignore=ignore)
    shutil.copyfile(kernel, staged / "boot/axon")
    image = tmp / "axonos.iso"
    subprocess.run(["grub-mkrescue", "-o", str(image), str(staged)], check=True)
    os.replace(image, output)
print(f"assemble-iso: wrote {output} using {initrd}")
