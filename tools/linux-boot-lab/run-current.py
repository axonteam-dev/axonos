#!/usr/bin/env python3
"""Audited current-build BIOS handoff. Uses only a private ISO/QEMU."""
from contextlib import nullcontext
import hashlib
import os
from pathlib import Path
import re
import selectors
import shutil
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
LAB = Path(__file__).resolve().parent
AUDITED = {
    "build/boot/kzip_stub.c.o": "18e62fc07d639a962dcc68607b2dd60732f5e232fa90fbe37bf6f7933a11f00a",
    "build/mem/bootmem.c.o": "e3143e3b225ad9960d9722a84101020a96c9b16514c470785fd12eb15a550983",
    "build/boot/multiboot.asm.o": "2ac4f2ab302b39c607d1f8e4d2ae61cf26ddc4ac993b673cc22cda7ab5c29500",
    "linker.stub.ld": "b61996510699fd937ec0ff526f1a22a66de63cc05e65a015ed78857419041381",
}
INPUTS = {
    "mem/bootmem.c": "4b3472f588b1efa75b4d7dd98beb1f25c59b2e01ff61d51e5fde0a7caf0e2d3c",
    "inc/bootmem.h": "8058a3d79446b1bede6bef279ba015af4de0935de40fc6e26a95cae50fd81900",
    "inc/paging.h": "e08da6440ace98698f63627c72162834dfe58ba03b2bbb063789015031708fe1",
}


def run(*args, **kwargs):
    return subprocess.run(args, check=True, **kwargs)


def elf(data):
    if data[:6] != b"\x7fELF\x02\x01":
        raise ValueError("not ELF64 LE")
    typ, machine = struct.unpack_from("<HH", data, 16)
    entry, phoff = struct.unpack_from("<QQ", data, 24)
    entsize, count = struct.unpack_from("<HH", data, 54)
    if typ != 2 or machine != 62 or entsize != 56 or not 0 < count <= 16:
        raise ValueError("unsupported ELF")
    if phoff + entsize * count > len(data):
        raise ValueError("truncated phdr table")
    segs = []
    for i in range(count):
        t, flags, off, va, pa, filesz, memsz, align = struct.unpack_from(
            "<IIQQQQQQ", data, phoff + i * entsize)
        if t != 1:
            continue
        if (not memsz or filesz > memsz or off + filesz > len(data) or
                not va or va != pa or va + memsz > 0x100000000):
            raise ValueError("unsupported PT_LOAD")
        segs.append((va, va + memsz, off, filesz, flags))
    if not segs or not any(a <= entry < b and f & 1 for a, b, _, _, f in segs):
        raise ValueError("entry is outside executable PT_LOAD")
    for i, (a, b, _, _, _) in enumerate(segs):
        if any(a < d and c < b for c, d, *_ in segs[:i]):
            raise ValueError("overlapping PT_LOADs")
    return entry, segs


def symbols(path):
    result = {}
    text = run("nm", "-n", str(path), stdout=subprocess.PIPE, text=True).stdout
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 3:
            try:
                value = int(parts[0], 16)
            except ValueError:
                continue
            if parts[2] in result:
                raise ValueError("duplicate ELF symbol " + parts[2])
            result[parts[2]] = value
    return result


def main():
    for tool in ("gcc", "ld", "nasm", "objcopy", "nm", "lz4",
                 "grub-mkrescue", "xorriso", "qemu-system-x86_64"):
        if not shutil.which(tool):
            raise SystemExit(f"missing {tool}")
    stub = (ROOT / "build/axonos.elf").read_bytes()
    payload = (ROOT / "build/axonos.payload.elf").read_bytes()
    for name, digest in AUDITED.items():
        if hashlib.sha256((ROOT / name).read_bytes()).hexdigest() != digest:
            raise SystemExit(f"STOP: unaudited bootstrap input {name}")
    inputs = {name: (ROOT / name).read_bytes() for name in INPUTS}
    if any(hashlib.sha256(inputs[name]).hexdigest() != digest for name, digest in INPUTS.items()):
        raise SystemExit("STOP: bootmem inputs changed; snapshot must be re-audited")
    initrd = ROOT / "build/axonos.sfs"
    se, ss = elf(stub)
    pe, ps = elf(payload)
    sym = symbols(ROOT / "build/axonos.elf")
    start = sym["_binary_build_payload_lz4_start"]
    end = sym["_binary_build_payload_lz4_end"]
    matches = [off + start - va for va, _, off, filesz, _ in ss
               if va <= start < end <= va + filesz]
    if len(matches) != 1:
        raise SystemExit("STOP: embedded payload not wholly in one file-backed PT_LOAD")
    embedded = stub[matches[0]:matches[0] + end - start]
    decoded = run("lz4", "-d", "-c", input=embedded, stdout=subprocess.PIPE).stdout
    if decoded != payload:
        raise SystemExit("STOP: embedded payload does not match manifest")
    stub_start = min(s[0] for s in ss)
    stub_end = sym["_end"]
    if (stub_end != max(s[1] for s in ss) or
            not any(a <= sym["stack_bottom"] < sym["stack_top"] <= b
                    for a, b, *_ in ss)):
        raise SystemExit("STOP: stub _end or stack outside validated PT_LOADs")
    if not initrd.is_file() or initrd.stat().st_size > 512 * 1024 * 1024:
        raise SystemExit("STOP: expected build/axonos.sfs, at most 512 MiB")
    with initrd.open("rb") as f:
        if f.read(4) != b"hsqs":
            raise SystemExit("STOP: initrd is not SquashFS")

    def ranges(xs):
        return "{ " + ", ".join("{0x%xULL,0x%xULL}" % (x[0], x[1]) for x in xs) + " }"
    def ints(xs):
        return "{ " + ", ".join("0x%xU" % x for x in xs) + " }"
    manifest = (
        f"#define LAB_STUB_FILE_SIZE {len(stub)}U\n"
        f"#define LAB_STUB_ENTRY 0x{se:x}U\n"
        f"#define LAB_STUB_START 0x{stub_start:x}ULL\n#define LAB_STUB_END 0x{stub_end:x}ULL\n"
        f"#define LAB_STUB_COUNT {len(ss)}U\n#define LAB_PAYLOAD_COUNT {len(ps)}U\n"
        f"#define LAB_STUB_RANGES {ranges(ss)}\n"
        f"#define LAB_STUB_AND_SCRATCH_RANGES {ranges(ss + [(0x5000000, 0x6000000)])}\n"
        f"#define LAB_PAYLOAD_RANGES {ranges(ps)}\n"
        f"#define LAB_STUB_OFFSETS {ints([x[2] for x in ss])}\n"
        f"#define LAB_STUB_FILESIZES {ints([x[3] for x in ss])}\n"
    )
    print(f"Current stub={hashlib.sha256(stub).hexdigest()} payload={hashlib.sha256(payload).hexdigest()} entry=0x{pe:x}", flush=True)
    print(f"stub segments={ss}\npayload segments={ps}", flush=True)
    os.makedirs("/tmp/opencode", exist_ok=True)
    with nullcontext(tempfile.mkdtemp(prefix="linux-current-", dir="/tmp/opencode")) as tmp:
        d = Path(tmp)
        run("ld", "-m", "elf_x86_64", "-z", "noexecstack", "-T", "linker.stub.ld",
            "-o", str(d / "relinked.elf"), "build/boot/multiboot.asm.o",
            "build/boot/kzip_stub.c.o", "build/mem/bootmem.c.o",
            "build/payload_blob.o", cwd=ROOT)
        if (d / "relinked.elf").read_bytes() != stub:
            raise SystemExit("STOP: current ELF differs from independently relinked audited objects")
        print(f"Audited relink matches current ELF; private artifacts: {d}", flush=True)
        (d / "linux_handoff_manifest.h").write_text(manifest)
        (d / "stub.elf").write_bytes(stub)
        for name, content in inputs.items():
            (d / Path(name).name).write_bytes(content)
        (d / "blob.asm").write_text(
            'section .rodata\n global lab_stub_start,lab_stub_end\n'
            f'lab_stub_start: incbin "{d}/stub.elf"\nlab_stub_end:\n'
            'section .note.GNU-stack noalloc noexec nowrite progbits\n')
        for src, name, fmt in ((LAB / "linux_boot_setup.asm", "setup", "bin"),
                               (LAB / "linux_boot_entry.asm", "entry.o", "elf32"),
                               (LAB / "linux_handoff_jump.asm", "jump.o", "elf32"),
                               (d / "blob.asm", "blob.o", "elf32")):
            run("nasm", "-f", fmt, str(src), "-o", str(d / name))
        common = ["gcc", "-m32", "-mno-sse", "-mno-sse2", "-mno-mmx", "-msoft-float",
                  "-std=c11", "-ffreestanding", "-fno-pie", "-fno-pic",
                  "-fno-stack-protector", "-fno-asynchronous-unwind-tables",
                  "-ffunction-sections", "-fdata-sections", "-O2", "-Wall", "-Wextra",
                  "-Werror", "-I", str(d), "-I", str(LAB), "-I", str(ROOT / "inc")]
        for src, name in ((LAB / "linux_handoff.c", "handoff.o"),
                          (LAB / "linux_bridge.c", "bridge.o"),
                          (LAB / "efi_check.c", "efi_check.o"),
                          (d / "bootmem.c", "bootmem.o")):
            run(*common, "-c", str(src), "-o", str(d / name))
        run("ld", "-m", "elf_i386", "--gc-sections", "-T", str(LAB / "linux_handoff.ld"),
            "-o", str(d / "handoff.elf"), *(str(d / x) for x in
            ("entry.o", "jump.o", "handoff.o", "bridge.o", "efi_check.o", "bootmem.o", "blob.o")))
        bridge_symbols = run("nm", "-n", str(d / "handoff.elf"), stdout=subprocess.PIPE, text=True).stdout
        match = re.search(r"^([0-9a-f]+) [A-Za-z] __bridge_end$", bridge_symbols, re.M)
        if not match:
            raise SystemExit("missing bridge end")
        init_size = int(match.group(1), 16) - 0x100000
        run("objcopy", "-O", "binary", str(d / "handoff.elf"), str(d / "payload"))
        raw = (d / "payload").read_bytes()
        if len(raw) > init_size or init_size > 0xf00000:
            raise SystemExit("bad bridge size")
        setup = bytearray((d / "setup").read_bytes())
        struct.pack_into("<I", setup, 0x1f4, (len(raw)+15)//16)
        struct.pack_into("<I", setup, 0x260, init_size)
        bootdir = d / "iso/boot"
        (bootdir / "grub").mkdir(parents=True)
        (bootdir / "bridge").write_bytes(setup + raw + bytes(-len(raw)%16))
        shutil.copyfile(initrd, bootdir / "initfs.sfs")
        (bootdir / "grub/grub.cfg").write_text(
            "serial --unit=0 --speed=115200\nterminal_output serial\n"
            "set timeout=0\nset default=0\nmenuentry 'AxonOS' {\n"
            " linux /boot/bridge axon.init=systemd\n initrd /boot/initfs.sfs\n}\n")
        run("grub-mkrescue", "-o", str(d / "lab.iso"), str(d / "iso"),
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        def boot(memory, seconds):
            args = ["qemu-system-x86_64", "-machine", "pc,accel=tcg", "-m", str(memory),
                    "-cdrom", str(d / "lab.iso"), "-boot", "d", "-display",
                    os.environ.get("AXON_QEMU_DISPLAY", "gtk" if
                        (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) else "none"),
                    "-serial", "stdio", "-monitor", "none", "-no-reboot", "-no-shutdown"]
            proc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            output, pending = bytearray(), b""
            attempted_at = None
            print(f"\nBIOS QEMU RAM={memory} MiB", flush=True)
            try:
                with selectors.DefaultSelector() as sel:
                    sel.register(proc.stdout, selectors.EVENT_READ)
                    deadline = time.monotonic() + seconds
                    while time.monotonic() < deadline:
                        if attempted_at is not None:
                            deadline = min(deadline, attempted_at + 20)
                        if not sel.select(max(0, deadline-time.monotonic())):
                            break
                        b = os.read(proc.stdout.fileno(), 4096)
                        if not b:
                            break
                        output.extend(b)
                        pending += b
                        while b"\n" in pending:
                            line, pending = pending.split(b"\n", 1)
                            if b"initfs: vfs " not in line:
                                print(line.decode(errors="replace"), flush=True)
                        if b"LINUX_HANDOFF STOP " in output:
                            break
                        if attempted_at is None and b"boot: trying init /usr/lib/systemd/systemd" in output:
                            attempted_at = time.monotonic()
                        if (b"initfs: unpacked successfully" in output and
                            b"pc[FORK] parent_pid=1 parent_name=systemd" in output and
                            b"path=/proc/cmdline" in output):
                            break
            finally:
                proc.terminate()
                proc.wait(timeout=5)
                proc.stdout.close()
            if pending and b"initfs: vfs " not in pending:
                print(pending.decode(errors="replace"), flush=True)
            return bytes(output)

        negative = boot(512, 40)
        if b"LINUX_HANDOFF STOP " not in negative or b"LINUX_HANDOFF JUMP" in negative:
            raise SystemExit("FAIL: low-memory layout was not rejected before jumping")
        print("PASS: low-memory layout rejected before stub load", flush=True)
        output = boot(2048, 120)
        required = (b"LINUX_HANDOFF PRECHECK_OK", b"LINUX_HANDOFF JUMP stub32",
                    b"BIOS-e820:", b"initfs: unpacked successfully",
                    b"boot: trying init /usr/lib/systemd/systemd",
                    b"path=/proc/cmdline", b"pc[FORK] parent_pid=1 parent_name=systemd")
        missing = [marker.decode() for marker in required if marker not in output]
        if missing:
            raise SystemExit(f"INCOMPLETE: missing markers {missing}")
        print(f"PASS: initfs mounted and systemd PID 1 executed and forked; full boot not verified. BIOS ISO: {d / 'lab.iso'}")


if __name__ == "__main__":
    main()
