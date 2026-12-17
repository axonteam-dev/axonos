#!/usr/bin/env python3
"""Use the existing disposable-QEMU lab runner with the fork/PROT_NONE guest."""
import importlib.util
from pathlib import Path
import shutil
import tempfile

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("shared_anon_lab",
                                              root / "tools/shared-anon-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)
with tempfile.TemporaryDirectory(prefix="shared-fork-fixture-", dir="/tmp/opencode") as tmp:
    lab.HERE = Path(tmp)
    shutil.copyfile(root / "tools/test-shared-anon-guest.c", lab.HERE / "guest.c")
    raise SystemExit(lab.main())
