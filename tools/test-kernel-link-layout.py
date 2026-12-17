#!/usr/bin/env python3
"""Build the experimental memory configuration without overlapping ET_EXEC."""
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
USER_EXEC_BASE = 0x400000


def kernel_end(payload):
    symbols = subprocess.run(
        ["nm", "-n", str(payload)], check=True, capture_output=True, text=True
    ).stdout
    for line in symbols.splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[2] == "_end":
            return int(fields[0], 16)
    raise RuntimeError(f"_end not found in {payload}")


with tempfile.TemporaryDirectory(prefix="axon-link-layout-", dir="/tmp/opencode") as tmp:
    directory = Path(tmp)
    config = directory / "experimental.cfg"
    base_config = (ROOT / "config.cfg").read_text()
    base_config = base_config.replace("AXON_EXPERIMENTAL_SMP=n", "AXON_EXPERIMENTAL_SMP=y")
    config.write_text(
        base_config
        + "\nAXON_EXPERIMENTAL_DIRECT_MAP=y\n"
        + "AXON_EXPERIMENTAL_HIGH_USER_FRAMES=y\n"
        + "AXON_EXPERIMENTAL_HIGH_FORK=y\n"
    )

    build = directory / "build"
    subprocess.run(
        ["make", "-j4", "kernel", f"BUILD_DIR={build}", f"CONFIG_FILE={config}"],
        cwd=ROOT, check=True,
    )
    end = kernel_end(build / "axonos.payload.elf")
    assert end <= USER_EXEC_BASE, f"kernel ends at {end:#x}, beyond {USER_EXEC_BASE:#x}"
    print(f"PASS: experimental kernel ends at {end:#x}, below {USER_EXEC_BASE:#x}")
