#!/usr/bin/env python3
"""Host-only tests; all CRCs in this file are synthetic, not an ABI profile."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


path = Path(__file__).with_name("gen-symvers-profile.py")
spec = importlib.util.spec_from_file_location("symvers_profile", path)
profile = importlib.util.module_from_spec(spec)
spec.loader.exec_module(profile)

CONFIG = b"CONFIG_MODVERSIONS=y\n"
SYMVERS = (b"0xdeadbeef\tmodule_layout\tvmlinux\tEXPORT_SYMBOL\t\n"
           b"0x12345678\t_printk\tvmlinux\tEXPORT_SYMBOL\t\n")


class ProfileTests(unittest.TestCase):
    def test_generate(self):
        result = profile.generate(SYMVERS, CONFIG, "6.6.0", ["_printk"])
        self.assertEqual(result["symbols"]["_printk"]["crc"], "0x12345678")
        self.assertIn("module_layout", result["symbols"])
        self.assertEqual(len(result["config_sha256"]), 64)

    def test_fail_closed(self):
        cases = [
            (SYMVERS, b"# CONFIG_MODVERSIONS is not set\n", "6.6.0", ["_printk"]),
            (SYMVERS, CONFIG, "6.7.0", ["_printk"]),
            (SYMVERS, CONFIG, "6.6.0", ["absent"]),
            (SYMVERS, CONFIG, "6.6.0", ["_printk", "_printk"]),
            (SYMVERS.replace(b"0xdeadbeef", b"0x00000000"),
             CONFIG, "6.6.0", ["_printk"]),
            (SYMVERS + SYMVERS, CONFIG, "6.6.0", ["_printk"]),
        ]
        for args in cases:
            with self.subTest(args=args), self.assertRaises(ValueError):
                profile.generate(*args)

    def test_cli_preserves_existing_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "Module.symvers").write_bytes(SYMVERS)
            (root / "config").write_bytes(CONFIG)
            output = root / "profile.json"
            output.write_text("existing")
            result = subprocess.run(
                [sys.executable, str(path), "--symvers", str(root / "Module.symvers"),
                 "--config", str(root / "config"), "--release", "6.6.0",
                 "--symbol", "_printk", "--output", str(output)],
                capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(output.read_text(), "existing")


if __name__ == "__main__":
    unittest.main()
