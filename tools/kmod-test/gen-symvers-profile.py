#!/usr/bin/env python3
"""Generate a CRC profile from a specific Linux build's Module.symvers.

The generated data alone does not establish binary or semantic compatibility.
The caller must verify the build configuration and the corresponding AxonOS
implementations before using it in a module loader.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import sys


IDENT = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
CRC = re.compile(r"^0x[0-9a-fA-F]{8}$")


def parse_symvers(data):
    entries = {}
    for number, line in enumerate(data.splitlines(), 1):
        fields = line.split()
        if not fields:
            continue
        if len(fields) not in (4, 5):
            raise ValueError(f"line {number}: expected four or five fields")
        crc, name, owner, export = fields[:4]
        namespace = fields[4] if len(fields) == 5 else ""
        if not CRC.fullmatch(crc) or not IDENT.fullmatch(name):
            raise ValueError(f"line {number}: invalid CRC or symbol")
        if export not in ("EXPORT_SYMBOL", "EXPORT_SYMBOL_GPL"):
            raise ValueError(f"line {number}: unsupported export type {export!r}")
        if namespace and not IDENT.fullmatch(namespace):
            raise ValueError(f"line {number}: invalid namespace")
        if name in entries:
            raise ValueError(f"line {number}: duplicate symbol {name}")
        entries[name] = {
            "crc": crc.lower(), "owner": owner, "export": export,
            "namespace": namespace,
        }
    return entries


def generate(symvers, config, release, names):
    if not re.fullmatch(r"6\.6\.[A-Za-z0-9._+-]+", release):
        raise ValueError("release must identify a Linux 6.6 build")
    if "CONFIG_MODVERSIONS=y" not in config.decode("utf-8").splitlines():
        raise ValueError("config must enable CONFIG_MODVERSIONS")
    if not names or len(names) != len(set(names)):
        raise ValueError("symbol list must be nonempty and contain no duplicates")
    if any(not IDENT.fullmatch(name) for name in names):
        raise ValueError("invalid symbol name")
    entries = parse_symvers(symvers.decode("utf-8"))
    requested = sorted(set(names) | {"module_layout"})
    missing = [name for name in requested if name not in entries]
    if missing:
        raise ValueError("missing symbols: " + ", ".join(missing))
    zero = [name for name in requested if int(entries[name]["crc"], 16) == 0]
    if zero:
        raise ValueError("zero CRCs: " + ", ".join(zero))
    return {
        "format": 1,
        "release": release,
        "symvers_sha256": hashlib.sha256(symvers).hexdigest(),
        "config_sha256": hashlib.sha256(config).hexdigest(),
        "symbols": {name: entries[name] for name in requested},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--symvers", required=True, type=Path)
    parser.add_argument("--config", required=True, type=Path)
    parser.add_argument("--release", required=True)
    parser.add_argument("--symbol", action="append", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        profile = generate(args.symvers.read_bytes(), args.config.read_bytes(),
                           args.release, args.symbol)
        # Never silently overwrite a previously selected ABI profile.
        with args.output.open("x", encoding="utf-8") as output:
            json.dump(profile, output, indent=2, sort_keys=True)
            output.write("\n")
    except (OSError, UnicodeError, ValueError) as exc:
        print(f"gen-symvers-profile: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
