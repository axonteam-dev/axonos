#!/usr/bin/env python3
"""Boot the shared-anon lab with a fail-closed SMP guest."""
import importlib.util
from pathlib import Path
import re
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("shared_anon_lab",
                                              root / "tools/shared-anon-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)
with tempfile.TemporaryDirectory(prefix="shared-smp-guard-", dir="/tmp/opencode") as tmp:
    lab.HERE = Path(tmp)
    if "--cpus" not in sys.argv and not any(arg.startswith("--cpus=") for arg in sys.argv):
        sys.argv.extend(["--cpus", "2"])
    if "--cpus" in sys.argv:
        cpus = int(sys.argv[sys.argv.index("--cpus") + 1])
    else:
        cpus = int(next(arg.split("=", 1)[1] for arg in sys.argv
                        if arg.startswith("--cpus=")))
    if cpus < 2 or cpus > 16:
        raise SystemExit("SMP guard requires 2..16 CPUs")
    fixture = (root / "tools/shared-anon-lab/smp-guard.c").read_text()
    (lab.HERE / "guest.c").write_text(f"#define EXPECTED_CPUS {cpus}\n" + fixture)
    if "--log" in sys.argv:
        log = Path(sys.argv[sys.argv.index("--log") + 1])
    else:
        inline = next((arg.split("=", 1)[1] for arg in sys.argv
                       if arg.startswith("--log=")), None)
        log = Path(inline) if inline else Path(tmp) / "serial.log"
        if not inline:
            sys.argv.extend(["--log", str(log)])
    result = lab.main()
    if result == 0:
        serial = log.read_text(errors="replace")
        for cpu in range(1, cpus):
            if not re.search(rf"SMP: AP cpu={cpu} apic_id=\d+ initialized", serial):
                print(f"FAIL: CPU {cpu} was not observed completing initialization")
                result = 1
    raise SystemExit(result)
