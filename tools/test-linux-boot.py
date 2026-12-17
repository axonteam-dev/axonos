#!/usr/bin/env python3
"""Build and boot an isolated Linux-protocol BIOS probe; never uses host disks."""
import os
import ctypes
from pathlib import Path
import re
import selectors
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
LAB = ROOT / "tools/linux-boot-lab"
MARKER = b"AXONTEST-initrd\n" + bytes(range(256)) * 96 + b"end"


def run(*args, **kw):
    return subprocess.run(args, check=True, **kw)


def test_bridge_host(d):
    """Synthetic positive and fail-closed cases, including graphics/overlaps."""
    library = d / "bridge.so"
    run("gcc", "-shared", "-fPIC", "-O2", "-I", str(LAB), "-I", str(ROOT / "inc"),
        str(LAB / "linux_bridge.c"), str(LAB / "efi_check.c"),
        str(ROOT / "mem/bootmem.c"), "-o", str(library))
    class Locations(ctypes.Structure):
        _fields_ = [(n, ctypes.c_uint32) for n in
                    ("params", "cmdline", "bridge_start", "bridge_end", "output")]
    lib = ctypes.CDLL(str(library))
    lib.linux_bridge_build.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                                      ctypes.POINTER(Locations), ctypes.c_void_p,
                                      ctypes.c_size_t]
    lib.linux_bridge_build.restype = ctypes.c_int
    class Range(ctypes.Structure):
        _fields_ = [("start", ctypes.c_uint64), ("end", ctypes.c_uint64)]
    lib.linux_bridge_check_writes.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(Range), ctypes.c_size_t,
        ctypes.POINTER(Range), ctypes.c_size_t]
    lib.linux_bridge_check_writes.restype = ctypes.c_int
    loc = Locations(0x70000, 0x80000, 0x100000, 0x120000, 0x110000)
    params = bytearray(4096)
    params[0x1e8] = 1
    struct.pack_into("<QQI", params, 0x2d0, 0, 64 * 1024 * 1024, 1)
    struct.pack_into("<II", params, 0x218, 0x300000, 0x5000)
    params[6], params[7], params[0xe], params[0xf] = 3, 80, 25, 1
    cmd = ctypes.create_string_buffer(b"axon.init=test", 2048)

    def build(p, location=loc, capacity=8192, command=cmd):
        src = (ctypes.c_ubyte * 4096).from_buffer_copy(p)
        output = (ctypes.c_ubyte * 8192)(*([0xa5] * 8192))
        ret = lib.linux_bridge_build(src, command, ctypes.byref(location), output, capacity)
        data = bytes(output)
        if ret < 0:
            assert data == b"\xa5" * 8192, "failure wrote to output"
        return ret, data

    def tags(data):
        result, pos = {}, 8
        while True:
            typ, size = struct.unpack_from("<II", data, pos)
            result[typ] = data[pos:pos + size]
            if not typ:
                return result
            pos += (size + 7) & ~7

    ret, data = build(params)
    assert ret > 0
    t = tags(data)
    assert set(t) == {0, 1, 3, 6, 8}
    assert t[1][8:] == b"axon.init=test\0"
    assert struct.unpack_from("<II", t[3], 8) == (0x300000, 0x305000)
    assert t[3][16:] == b"initfs\0"
    assert struct.unpack_from("<II", t[6], 8) == (24, 0)
    assert struct.unpack_from("<QIIIBB", t[8], 8) == (0xb8000, 160, 80, 25, 16, 2)
    gfx = params.copy()
    gfx[0xf] = 0x23
    struct.pack_into("<HHH", gfx, 0x12, 800, 600, 32)
    struct.pack_into("<I", gfx, 0x18, 0xe0000000)
    struct.pack_into("<H", gfx, 0x24, 3200)
    gfx[0x26:0x2c] = bytes([8, 16, 8, 8, 8, 0])
    ret, data = build(gfx)
    assert ret > 0
    fb = tags(data)[8]
    assert struct.unpack_from("<QIIIBB", fb, 8) == (0xe0000000, 3200, 800, 600, 32, 1)
    assert fb[32:38] == bytes([16, 8, 8, 8, 0, 8])
    bad = []
    q = params.copy(); struct.pack_into("<Q", q, 0x250, 1); bad.append(q)
    q = params.copy(); struct.pack_into("<I", q, 0xc0, 1); bad.append(q)
    q = params.copy(); struct.pack_into("<I", q, 0x218, 0x100000); bad.append(q)
    q = params.copy(); struct.pack_into("<QQ", q, 0x2d0, 0xfffffffffffff000, 0x2000); bad.append(q)
    q = params.copy(); q[0x1e8] = 2
    struct.pack_into("<QQI", q, 0x2d0 + 20, 0x301000, 0x1000, 2); bad.append(q)
    q = params.copy(); struct.pack_into("<I", q, 0x1c0, 0x34364c45); bad.append(q)
    q = params.copy(); q[0xf] = 0x42; bad.append(q)
    q = gfx.copy(); q[0x29] = 16; bad.append(q)
    q = gfx.copy(); struct.pack_into("<I", q, 0x18, 0x300000); bad.append(q)
    for p in bad:
        assert build(p)[0] < 0
    assert build(params, capacity=64)[0] < 0
    assert build(params, Locations(0x70000, 0x80000, 0x100000, 0x120000, 0x200000))[0] < 0
    assert build(params, command=ctypes.create_string_buffer(b"x" * 2048, 2048))[0] < 0

    def plan(p, writes, protected):
        src = (ctypes.c_ubyte * 4096).from_buffer_copy(p)
        wa = (Range * len(writes))(*(Range(*r) for r in writes))
        pa = (Range * len(protected))(*(Range(*r) for r in protected))
        result = lib.linux_bridge_check_writes(src, wa, len(writes), pa, len(protected))
        assert bytes(src) == bytes(p)
        return result

    live = [(0x70000, 0x71000), (0x80000, 0x80800),  # params, cmd
            (0x100000, 0x120000), (0x300000, 0x305000),  # bridge, initrd
            (0xe0000000, 0xe0200000)]  # framebuffer
    assert plan(params, [(0x200000, 0x201000), (0x201000, 0x202000)], live) == 0
    for candidate in ([(0x100000, 0x101000)], [(0x304000, 0x306000)],
                      [(0x70000, 0x71000)], [(0x80000, 0x81000)],
                      [(0x200000, 0x202000), (0x201000, 0x203000)],
                      [(0x4000000, 0x4001000)], [(0xfffff000, 0x100001000)],
                      [(0x200000, 0x200000)]):
        assert plan(params, candidate, live) < 0
    q = params.copy(); q[0x1e8] = 2
    struct.pack_into("<QQI", q, 0x2d0 + 20, 0x201000, 0x1000, 2)
    assert plan(q, [(0x200000, 0x203000)], live) < 0
    assert plan(params, [(0x200000, 0x201000)], [(1, 1)]) < 0
    q = params.copy(); struct.pack_into("<Q", q, 0x2d0 + 8, 0x100000000)
    assert plan(q, [(0xe0000000, 0xe0001000)], live) < 0
    print("PASS: MB2 tags and fail-closed write preflight (synthetic maps/ranges)")


def main():
    for tool in ("nasm", "gcc", "ld", "objcopy", "grub-mkrescue",
                 "xorriso", "qemu-system-x86_64"):
        if not shutil.which(tool):
            raise SystemExit(f"missing required tool: {tool}")
    os.makedirs("/tmp/opencode", exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="linux-boot-", dir="/tmp/opencode") as tmp:
        d = Path(tmp)
        test_bridge_host(d)
        common = ["gcc", "-m32", "-mno-sse", "-mno-sse2", "-mno-mmx", "-msoft-float",
                  "-std=c11", "-ffreestanding", "-fno-pie",
                  "-fno-pic", "-fno-stack-protector", "-fno-asynchronous-unwind-tables",
                  "-ffunction-sections", "-fdata-sections", "-O2",
                  "-Wall", "-Wextra", "-Werror", "-I", str(LAB),
                  "-I", str(ROOT / "inc")]
        run("nasm", "-f", "bin", str(LAB / "linux_boot_setup.asm"),
            "-o", str(d / "setup"))
        run("nasm", "-f", "elf32", str(LAB / "linux_boot_entry.asm"),
            "-o", str(d / "entry.o"))
        for source, obj in ((LAB / "linux_boot_probe.c", "probe.o"),
                            (LAB / "linux_bridge.c", "bridge.o"),
                            (LAB / "efi_check.c", "efi_check.o"),
                            (ROOT / "mem/bootmem.c", "bootmem.o")):
            run(*common, "-c", str(source), "-o", str(d / obj))
        run("ld", "-m", "elf_i386", "--gc-sections", "-T",
            str(LAB / "linux_boot.ld"), "-o", str(d / "probe.elf"),
            str(d / "entry.o"), str(d / "probe.o"), str(d / "bridge.o"),
            str(d / "efi_check.o"), str(d / "bootmem.o"))
        run("objcopy", "-O", "binary", str(d / "probe.elf"), str(d / "payload"))
        setup, payload = bytearray((d / "setup").read_bytes()), (d / "payload").read_bytes()
        assert len(setup) == 2560 and setup[0x202:0x206] == b"HdrS"
        assert len(payload) <= 0x20000
        struct.pack_into("<I", setup, 0x1f4, (len(payload) + 15) // 16)
        image = bytes(setup) + payload + bytes(-len(payload) % 16)
        iso_dir = d / "iso/boot/grub"
        iso_dir.mkdir(parents=True)
        (d / "iso/boot/probe").write_bytes(image)
        real_initrd = ROOT / "build/axonos.sfs"
        cases = [(128, False, False), (512, False, False), (512, True, False)]
        if real_initrd.is_file():
            cases.append((1024, False, True))
        else:
            print("SKIP: build/axonos.sfs unavailable; real initrd not tested")
        for memory, graphics, real in cases:
            initrd_path = d / "iso/boot/initfs.sfs"
            if real:
                shutil.copyfile(real_initrd, initrd_path)
                expected_size = real_initrd.stat().st_size
                with real_initrd.open("rb") as source:
                    expected_head = source.read(8)
                assert expected_head[:4] == b"hsqs"
            else:
                initrd_path.write_bytes(MARKER)
                expected_size, expected_head = len(MARKER), MARKER[:8]
            (iso_dir / "grub.cfg").write_text(
                "serial --unit=0 --speed=115200\nterminal_output serial\n"
                "set timeout=0\nset default=0\n" +
                ("insmod all_video\nset gfxpayload=800x600x32\n" if graphics else "") +
                "menuentry 'Linux protocol probe' {\n"
                "  linux /boot/probe axon_probe=real-boot-params\n"
                "  initrd /boot/initfs.sfs\n}\n")
            run("grub-mkrescue", "-o", str(d / "probe.iso"), str(d / "iso"),
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            args = ["qemu-system-x86_64", "-machine", "pc,accel=tcg",
                 "-m", str(memory), "-cdrom", str(d / "probe.iso"),
                 "-boot", "d", "-display", os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                     (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
                 "-serial", "stdio",
                 "-monitor", "none", "-no-reboot", "-no-shutdown"]
            process = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            chunks = bytearray()
            try:
                import time
                deadline = time.monotonic() + (90 if real else 30)
                with selectors.DefaultSelector() as sel:
                    sel.register(process.stdout, selectors.EVENT_READ)
                    while b"LINUX_PROBE DONE\n" not in chunks:
                        left = deadline - time.monotonic()
                        if left <= 0 or not sel.select(left):
                            raise AssertionError(f"QEMU timeout, serial: {bytes(chunks)!r}")
                        data = os.read(process.stdout.fileno(), 4096)
                        if not data:
                            raise AssertionError(f"QEMU exited early: {bytes(chunks)!r}")
                        chunks.extend(data)
            finally:
                process.terminate()
                process.wait(timeout=5)
                process.stdout.close()
            output = chunks.decode(errors="replace").replace("\r", "")
            print(f"BIOS RAM={memory} MiB graphics={graphics} real_initrd={real}\n{output}")
            m = re.search(r"params=([0-9a-f]{8}) loader=([0-9a-f]{8}) "
                          r"e820=([0-9a-f]{8}) cmd=([0-9a-f]{8}) "
                          r"initrd=([0-9a-f]{8}) size=([0-9a-f]{8})", output)
            assert m, "missing boot_params diagnostics"
            params, loader, count, cmd, initrd, size = (int(x, 16) for x in m.groups())
            assert 0 < params < 0x100000 and loader and 0 < count <= 128
            assert cmd and initrd and size == expected_size
            assert "LINUX_PROBE E820_OK ranges=" in output
            assert "axon_probe=real-boot-params" in output
            assert f"LINUX_PROBE initrd_first8={expected_head.hex()}" in output
            assert re.search(r"LINUX_PROBE RESERVE_OK initrd_free_before=[0-9a-f]{8} "
                             r"initrd_free_after=00000000 params_free_after=00000000 "
                             r"unchanged=yes", output)
            assert "LINUX_BRIDGE MB2_OK" in output
            assert "LINUX_BRIDGE PREFLIGHT_OVERLAPS_REJECTED" in output
            assert "LINUX_BRIDGE HANDOFF_BLOCKED" in output
            if graphics:
                assert re.search(r"LINUX_PROBE video=000000(23|70)", output), "no linear framebuffer"
    print("PASS: isolated GRUB BIOS Linux-protocol boot and real E820 parsing")


if __name__ == "__main__":
    main()
