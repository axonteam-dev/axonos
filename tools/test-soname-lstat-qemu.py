#!/usr/bin/env python3
"""Boot a minimal guest to test lstat and stat of a shared-library symlink."""
import importlib.util
from pathlib import Path
import shutil
import tempfile

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("shared_anon_lab",
                                              root / "tools/shared-anon-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)
with tempfile.TemporaryDirectory(prefix="axon-soname-lstat-", dir="/tmp/opencode") as tmp:
    lab.HERE = Path(tmp)
    shutil.copyfile(root / "tools/shared-anon-lab/soname-lstat.c", lab.HERE / "guest.c")
    raise SystemExit(lab.main())
