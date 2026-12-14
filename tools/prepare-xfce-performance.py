#!/usr/bin/env python3
"""Install lightweight system XFCE defaults for AxonOS's software framebuffer."""
from pathlib import Path
import sys
import xml.etree.ElementTree as ET


def channel_defaults(directory, name, group, settings):
    path = directory / f"{name}.xml"
    if path.is_symlink():
        raise ValueError(f"refusing symlink: {path}")
    if path.exists():
        tree = ET.parse(path)
        channel = tree.getroot()
        if channel.tag != "channel" or channel.get("name") != name:
            raise ValueError(f"unexpected XFCE channel: {path}")
    else:
        channel = ET.Element("channel", name=name, version="1.0")
        tree = ET.ElementTree(channel)
    groups = channel.findall(f"./property[@name='{group}']")
    if len(groups) > 1:
        raise ValueError(f"ambiguous XFCE group: {path}: {group}")
    parent = groups[0] if groups else ET.SubElement(
        channel, "property", name=group, type="empty")
    for key, kind, value in settings:
        properties = parent.findall(f"./property[@name='{key}']")
        if len(properties) > 1:
            raise ValueError(f"ambiguous XFCE setting: {path}: {key}")
        # Preserve a choice already present in a cached staging root. Actual
        # user preferences in ~/.config always override these XDG defaults.
        if not properties:
            ET.SubElement(parent, "property", name=key, type=kind, value=value)
    ET.indent(tree, space="  ")
    tree.write(path, encoding="UTF-8", xml_declaration=True)


def prepare(root):
    if not (root / "etc/debian_version").is_file():
        raise ValueError(f"not a Debian root: {root}")
    directory = root / "etc/xdg/xfce4/xfconf/xfce-perchannel-xml"
    for parent in (directory, *directory.parents):
        if parent == root:
            break
        if parent.is_symlink():
            raise ValueError(f"refusing symlink: {parent}")
    directory.mkdir(parents=True, exist_ok=True)
    channel_defaults(directory, "xfwm4", "general", [
        ("use_compositing", "bool", "false"),
    ])
    channel_defaults(directory, "xsettings", "Gtk", [
        ("EnableAnimations", "bool", "false"),
    ])


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {sys.argv[0]} ROOTFS")
    prepare(Path(sys.argv[1]).absolute())
