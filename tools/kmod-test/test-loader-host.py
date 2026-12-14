#!/usr/bin/env python3
"""Negative ELF loader tests using host stubs; does not execute module code."""
import ctypes
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def section(data, wanted):
    shoff = struct.unpack_from("<Q", data, 40)[0]
    count, strings_index = struct.unpack_from("<HH", data, 60)
    strings_offset = struct.unpack_from("<Q", data, shoff + strings_index * 64 + 24)[0]
    for i in range(count):
        entry = shoff + i * 64
        name = strings_offset + struct.unpack_from("<I", data, entry)[0]
        end = data.index(0, name)
        if data[name:end] == wanted.encode():
            return entry
    raise AssertionError(f"missing section {wanted}")


def run():
    with tempfile.TemporaryDirectory(prefix="kmod-host-") as temp:
        d = Path(temp)
        subprocess.run(["gcc", "-shared", "-fPIC", "-fno-builtin", "-I",
                        str(ROOT / "inc"), str(ROOT / "core/kmod.c"),
                        str(ROOT / "tools/kmod-test/host-stubs.c"),
                        "-o", str(d / "loader.so")], check=True)
        subprocess.run(["as", "--64", "-o", str(d / "hello.ko"),
                        str(ROOT / "tools/kmod-test/hello.S")], check=True)
        lib = ctypes.CDLL(str(d / "loader.so"), mode=ctypes.RTLD_LOCAL)
        lib.kmod_load.argtypes = [ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.c_char_p, ctypes.c_char_p]
        lib.kmod_load.restype = ctypes.c_int
        lib.kmod_test_allocations.restype = ctypes.c_long

        def reject(label, data, expected):
            buf = ctypes.create_string_buffer(bytes(data))
            rc = lib.kmod_load(buf, len(data), None, None)
            assert rc == expected, f"{label}: {rc}, expected {expected}"
            assert lib.kmod_test_allocations() == 0, f"{label}: leaked allocations"
            print("PASS:", label)

        original = bytearray((d / "hello.ko").read_bytes())
        data = original.copy()
        data[0] = 0
        reject("bad ELF magic", data, -8)

        data = original.copy()
        shstr = section(data, ".shstrtab")
        offset, size = struct.unpack_from("<QQ", data, shstr + 24)
        data[offset + size - 1] = ord("x")
        reject("unterminated section strings", data, -8)

        data = original.copy()
        shstr = section(data, ".shstrtab")
        size = struct.unpack_from("<Q", data, shstr + 32)[0]
        struct.pack_into("<I", data, section(data, ".modinfo"), size)
        reject("out-of-range section name", data, -8)

        data = original.copy()
        modinfo = section(data, ".modinfo")
        offset, size = struct.unpack_from("<QQ", data, modinfo + 24)
        data[offset + size - 1] = ord("x")
        reject("unterminated modinfo", data, -8)

        data = original.copy()
        struct.pack_into("<Q", data, section(data, ".gnu.linkonce.this_module") + 32, 80)
        reject("wrong module layout", data, -8)

        (d / "version").write_bytes(b"\0" * 64)
        subprocess.run(["objcopy", "--add-section", "__versions=" + str(d / "version"),
                        str(d / "hello.ko"), str(d / "versioned.ko")], check=True)
        reject("unsupported CONFIG_MODVERSIONS", (d / "versioned.ko").read_bytes(), -95)

        subprocess.run(["objcopy", "--add-section", "__param=" + str(d / "version"),
                        str(d / "hello.ko"), str(d / "param.ko")], check=True)
        reject("unsupported parameter section without modinfo tag",
               (d / "param.ko").read_bytes(), -95)


if __name__ == "__main__":
    run()
