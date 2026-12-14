#!/usr/bin/env python3
"""Run only the repository's fixed failure fixture in a host test loader."""
import ctypes
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory(prefix="kmod-init-fail-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    subprocess.run(["gcc", "-shared", "-fPIC", "-fno-builtin", "-I",
                    str(ROOT / "inc"), str(ROOT / "core/kmod.c"),
                    str(ROOT / "tools/kmod-test/host-exec-stubs.c"),
                    "-o", str(tmp / "loader.so")], check=True)
    subprocess.run(["as", "--64", str(ROOT / "tools/kmod-test/fail.S"),
                    "-o", str(tmp / "fail.ko")], check=True)
    lib = ctypes.CDLL(str(tmp / "loader.so"), mode=ctypes.RTLD_LOCAL)
    lib.kmod_load.argtypes = [ctypes.c_void_p, ctypes.c_size_t,
                              ctypes.c_char_p, ctypes.c_char_p]
    lib.kmod_load.restype = ctypes.c_int
    lib.kmod_show_modules.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
    lib.kmod_show_modules.restype = ctypes.c_size_t
    lib.kmod_unload.argtypes = [ctypes.c_char_p, ctypes.c_uint]
    lib.kmod_unload.restype = ctypes.c_int
    lib.kmod_test_allocations.restype = ctypes.c_long
    data = (tmp / "fail.ko").read_bytes()
    image = ctypes.create_string_buffer(data)
    for _ in range(2):
        assert lib.kmod_load(image, len(data), None, None) == -22
        assert lib.kmod_test_allocations() == 0
        listing = ctypes.create_string_buffer(256)
        assert lib.kmod_show_modules(listing, len(listing)) == 0
    print("PASS: failed module init releases allocations and permits retry")
    # Turn the repository fixture's `mov $-22,%eax` into `mov $0,%eax`.
    failure = b"\xb8\xea\xff\xff\xff\xc3"
    success = b"\xb8\x00\x00\x00\x00\xc3"
    assert data.count(failure) == 1
    ok = ctypes.create_string_buffer(data.replace(failure, success))
    assert lib.kmod_load(ok, len(data), None, None) == 0
    assert lib.kmod_unload(b"fail", 0) == -95
    assert lib.kmod_unload(b"missing", 0) == -2
    listing = ctypes.create_string_buffer(256)
    assert lib.kmod_show_modules(listing, len(listing)) > 0
    assert b"fail" in listing.value
    print("PASS: unsafe module unload is rejected and module remains listed")
