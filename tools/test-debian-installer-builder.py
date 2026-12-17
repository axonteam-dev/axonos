#!/usr/bin/env python3
"""Verify that the Debian compatibility builder rejects unknown inputs."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
script = root / "tools/debian-installer-lab/build-full-test.py"
help_result = subprocess.run(["python3", str(script), "--help"],
                             text=True, capture_output=True, check=True)
assert "--axon-devfs-adapter" in help_result.stdout
with tempfile.TemporaryDirectory(prefix="axon-di-builder-", dir="/tmp/opencode") as tmp:
    directory = Path(tmp)
    iso, kernel, output = directory / "not-debian.iso", directory / "kernel", directory / "output"
    iso.write_bytes(b"not the expected ISO")
    kernel.write_bytes(b"not used")
    result = subprocess.run(
        ["python3", str(script), "--debian-iso", str(iso), "--kernel", str(kernel),
         "--output-dir", str(output), "--axon-devfs-adapter"],
        text=True, capture_output=True)
    assert result.returncode != 0
    assert "fingerprint differs" in result.stderr
    assert not output.exists()
    assert iso.read_bytes() == b"not the expected ISO"
    assert kernel.read_bytes() == b"not used"
print("PASS: Debian compatibility builder rejects unknown input before creating output")
