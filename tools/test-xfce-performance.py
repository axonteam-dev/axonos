#!/usr/bin/env python3
"""Check lightweight defaults, idempotence, and preservation of user choices."""
from pathlib import Path
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET

TOOLS = Path(__file__).resolve().parent


class PerformanceDefaults(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(dir="/tmp/opencode", prefix="xfce-perf-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "etc").mkdir()
        (self.root / "etc/debian_version").write_text("13\n")
        self.channels = self.root / "etc/xdg/xfce4/xfconf/xfce-perchannel-xml"

    def run_helper(self, success=True):
        result = subprocess.run(["python3", str(TOOLS / "prepare-xfce-performance.py"),
                                 str(self.root)], capture_output=True, text=True)
        self.assertEqual(result.returncode == 0, success, result.stderr)

    def test_defaults_and_idempotence(self):
        self.run_helper()
        before = {}
        for channel, group, setting in [("xfwm4", "general", "use_compositing"),
                                         ("xsettings", "Gtk", "EnableAnimations")]:
            path = self.channels / f"{channel}.xml"
            before[path] = path.read_bytes()
            prop = ET.parse(path).find(f"./property[@name='{group}']/property[@name='{setting}']")
            self.assertEqual(prop.attrib, {"name": setting, "type": "bool", "value": "false"})
        self.run_helper()
        for path, data in before.items():
            self.assertEqual(path.read_bytes(), data)

    def test_existing_choices_and_user_home_untouched(self):
        self.channels.mkdir(parents=True)
        path = self.channels / "xfwm4.xml"
        path.write_text('<channel name="xfwm4" version="1.0">'
                        '<property name="general" type="empty">'
                        '<property name="use_compositing" type="bool" value="true"/>'
                        '<property name="theme" type="string" value="Custom"/>'
                        '</property></channel>')
        home = self.root / "root/.config/xfce4/xfconf/xfce-perchannel-xml"
        home.mkdir(parents=True)
        user = home / "xsettings.xml"
        user.write_text("custom user data\n")
        self.run_helper()
        tree = ET.parse(path)
        self.assertEqual(tree.find(".//property[@name='use_compositing']").get("value"), "true")
        self.assertEqual(tree.find(".//property[@name='theme']").get("value"), "Custom")
        self.assertEqual(user.read_text(), "custom user data\n")

    def test_merge_existing_theme(self):
        self.channels.mkdir(parents=True)
        path = self.channels / "xsettings.xml"
        path.write_text('<channel name="xsettings" version="1.0">'
                        '<property name="Net" type="empty">'
                        '<property name="ThemeName" type="string" value="Xfce"/>'
                        '</property></channel>')
        self.run_helper()
        tree = ET.parse(path)
        self.assertEqual(tree.find(".//property[@name='ThemeName']").get("value"), "Xfce")
        self.assertEqual(tree.find(".//property[@name='EnableAnimations']").get("value"), "false")

    def test_symlink_and_invalid_xml_rejected(self):
        self.channels.mkdir(parents=True)
        target = self.root / "untouched"
        target.write_text("keep\n")
        (self.channels / "xfwm4.xml").symlink_to(target)
        self.run_helper(False)
        self.assertEqual(target.read_text(), "keep\n")
        (self.channels / "xfwm4.xml").unlink()
        (self.channels / "xfwm4.xml").write_text("<invalid")
        self.run_helper(False)
        self.assertEqual((self.channels / "xfwm4.xml").read_text(), "<invalid")

    def test_build_integration(self):
        build = (TOOLS / "build-glibc-iso.sh").read_text()
        assets = build.index('bash "$ROOT/tools/prepare-xfce-assets.sh"')
        defaults = build.index('python3 "$ROOT/tools/prepare-xfce-performance.py"')
        caches = build.index('bash "$ROOT/tools/prepare-xfce-caches.sh"')
        packing = build.index("mksquashfs", caches)
        self.assertLess(assets, defaults)
        self.assertLess(defaults, caches)
        self.assertLess(caches, packing)


if __name__ == "__main__":
    unittest.main()
