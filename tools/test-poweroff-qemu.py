#!/usr/bin/env python3
"""Confirm guest poweroff actually exits a visible QEMU without any disk."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text()
source = source.replace('HERE / "guest.c"', 'HERE / "poweroff-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
source = source.replace('"-nic", "none", "-no-reboot", "-no-shutdown"',
                        '"-nic", "none", "-no-reboot"', 1)
anchor = '        text = data.decode(errors="replace")'
assert source.count(anchor) == 1
source = source.replace(
    anchor,
    '        if outcome == "QEMU exited" and proc.returncode == 0 and '
    'b"POWER_LAB REQUEST\\n" in data and b"acpi: S5 PM1 write" in data:\n'
    '            outcome = "pass"\n' + anchor, 1)
namespace = {"__file__": str(runner), "__name__": "axon_poweroff_guest"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
