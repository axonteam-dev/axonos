#!/usr/bin/env python3
"""Run the bounded, freestanding JIT mprotect regression."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "jit-syscall-guest.c"')
namespace = {"__file__": str(runner), "__name__": "axon_jit_mprotect"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
