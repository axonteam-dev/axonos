#!/usr/bin/env python3
"""A zero exit status must not hide ldconfig mmap failures."""
import importlib.util
from pathlib import Path

root = Path(__file__).resolve().parents[1]
path = root / "tools/installer-copy-lab/systemd-smoke.py"
spec = importlib.util.spec_from_file_location("systemd_smoke", path)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
assert module.ldconfig_succeeded(0, b"normal output")
assert not module.ldconfig_succeeded(1, b"normal output")
assert not module.ldconfig_succeeded(0, b"ldconfig: Cannot mmap file /lib/libc.so.6")
print("PASS: ldconfig mmap failures are not classified as success")
