#!/usr/bin/env python3
"""Verify that high-memory policy accounts for AP boot configuration."""
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / "cpu/smp/smp.c").read_text()

policy_start = source.index("#ifndef AXON_BOOT_ENABLE_APS")
policy_end = source.index("\n/* AP trampoline mailbox", policy_start)
function_start = source.index("int smp_single_cpu_execution(void)")
function_end = source.index("\n}\n", function_start) + 3

program = (
    "#include <assert.h>\n"
    "static int smp_ncpus = 1;\n"
    + source[policy_start:policy_end]
    + "\n"
    + source[function_start:function_end]
    + r'''
int main(void)
{
    assert(smp_single_cpu_execution());
    smp_ncpus = 4;
#if AXON_BOOT_ENABLE_APS
    assert(!smp_single_cpu_execution());
#else
    assert(smp_single_cpu_execution());
#endif
    return 0;
}
'''
)

configurations = (
    [],
    ["-DAXON_EXPERIMENTAL_SMP=1"],
    ["-DAXON_EXPERIMENTAL_SMP=1", "-DAXON_BOOT_ENABLE_APS=0"],
    ["-DAXON_BOOT_ENABLE_APS=1"],
)

with tempfile.TemporaryDirectory(prefix="axon-smp-policy-", dir="/tmp/opencode") as tmp:
    directory = Path(tmp)
    test_source = directory / "test.c"
    executable = directory / "test"
    test_source.write_text(program)

    for flags in configurations:
        subprocess.run(
            ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
             *flags, str(test_source), "-o", str(executable)],
            check=True,
        )
        subprocess.run([str(executable)], check=True)

print("PASS: single-CPU policy respects topology and AP boot override")
