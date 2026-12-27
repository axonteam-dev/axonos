#!/usr/bin/env python3
"""Run a short multi-process SMP smoke test in a disposable four-vCPU VM."""
import importlib.util
from pathlib import Path
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("shared_anon_lab",
                                              root / "tools/shared-anon-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)
with tempfile.TemporaryDirectory(prefix="smp-process-stress-", dir="/tmp/opencode") as tmp:
    lab.HERE = Path(tmp)
    wait_any = "--wait-any" in sys.argv
    if wait_any:
        sys.argv.remove("--wait-any")
    affinity = "--affinity" in sys.argv
    if affinity:
        sys.argv.remove("--affinity")
    fixture = (root / "tools/shared-anon-lab/smp-process-stress.c").read_text()
    (lab.HERE / "guest.c").write_text(
        f"#define WAIT_ANY {int(wait_any)}\n#define TEST_AFFINITY {int(affinity)}\n" + fixture)
    if "--cpus" in sys.argv or any(arg.startswith("--cpus=") for arg in sys.argv):
        raise SystemExit("this fixture requires exactly four CPUs")
    sys.argv.extend(["--cpus", "4"])
    raise SystemExit(lab.main())
