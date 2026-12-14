#!/usr/bin/env python3
"""Verify module packaging in a private root, including merged-/usr safety."""
import importlib.util
from pathlib import Path
import tempfile

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("autofs_install", root / "tools/autofs-test/install-module.py")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
with tempfile.TemporaryDirectory(prefix="axon-autofs-install-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    staged = tmp / "root"
    (staged / "usr/lib").mkdir(parents=True)
    (staged / "lib").symlink_to("usr/lib")
    (staged / "etc").mkdir()
    (staged / "etc/modules").write_text("# keep user modules\nhello\n")
    ko = tmp / "autofs4.ko"
    ko.write_bytes(b"fixture module")
    installed = module.install(staged, ko)
    assert installed.read_bytes() == ko.read_bytes()
    before = (staged / "etc/modules").read_text()
    assert before.startswith("# keep user modules\nhello\n")
    assert before.count("/autofs4.ko") == 1
    assert not (installed.parents[3] / "modules.builtin").read_text()
    module.install(staged, ko)
    assert (staged / "etc/modules").read_text() == before
    ko.write_bytes(b"different")
    try:
        module.install(staged, ko)
    except ValueError:
        pass
    else:
        raise AssertionError("different existing module overwritten")
    (staged / "etc/modules").unlink()
    (staged / "etc/modules").symlink_to(tmp / "outside")
    try:
        module.install(staged, installed)
    except ValueError:
        pass
    else:
        raise AssertionError("escaped root")
print("PASS: module packaging preserves boot entries and rejects escaped paths/overwrites")
