#!/usr/bin/env python3
"""Verify mprotect over a hole fails without inventing a mapping."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text().replace('HERE / "guest.c"', 'HERE / "mprotect-hole-guest.c"')
namespace = {"__file__": str(runner), "__name__": "axon_mprotect_hole"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
