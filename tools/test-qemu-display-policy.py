#!/usr/bin/env python3
"""Verify GUI and unattended display selection in the QEMU Python runners."""
import ast
from pathlib import Path
from types import SimpleNamespace

root = Path(__file__).resolve().parents[1]
paths = [
    "tools/shared-anon-lab/run.py",
    "tools/server-block-lab/run.py",
    "tools/high-memory-lab/run.py",
    "tools/autofs-test/test-axon.py",
    "tools/autofs-test/test-reference-linux.py",
    "tools/test-shared-anon-qemu.py",
    "tools/test-serial-console.py",
    "tools/linux-boot-lab/run-current.py",
    "tools/linux-boot-lab/run-kernel.py",
    "tools/linux-boot-lab/test-image.py",
    "tools/test-linux-boot.py",
]
for path in paths:
    tree = ast.parse((root / path).read_text(), filename=path)
    choices = []
    for node in ast.walk(tree):
        if not isinstance(node, ast.List):
            continue
        for i, element in enumerate(node.elts[:-1]):
            if isinstance(element, ast.Constant) and element.value == "-display":
                choices.append(node.elts[i + 1])
    assert len(choices) == 1, path
    expr = compile(ast.Expression(choices[0]), path, "eval")
    for env, expected in (({}, "none"), ({"DISPLAY": ":0"}, "gtk"),
                          ({"WAYLAND_DISPLAY": "wayland-0"}, "gtk"),
                          ({"DISPLAY": ":0", "AXON_QEMU_DISPLAY": "none"}, "none"),
                          ({"AXON_QEMU_DISPLAY": "sdl"}, "sdl")):
        assert eval(expr, {"os": SimpleNamespace(environ=env)}) == expected, path
print("PASS: QEMU runners select a visible desktop or explicit headless mode")
