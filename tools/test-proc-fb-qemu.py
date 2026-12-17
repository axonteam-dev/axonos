#!/usr/bin/env python3
"""Boot a visible VMware-SVGA guest and verify /proc/fb."""
import importlib.util
from pathlib import Path
import shutil
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("shared_anon_lab",
                                              root / "tools/shared-anon-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)
with tempfile.TemporaryDirectory(prefix="axon-proc-fb-", dir="/tmp/opencode") as tmp:
    lab.HERE = Path(tmp)
    shutil.copyfile(root / "tools/shared-anon-lab/proc-fb.c", lab.HERE / "guest.c")
    if "--vga" in sys.argv or any(arg.startswith("--vga=") for arg in sys.argv):
        raise SystemExit("this fixture requires the VMware video adapter")
    sys.argv.extend(["--vga", "vmware"])
    raise SystemExit(lab.main())
