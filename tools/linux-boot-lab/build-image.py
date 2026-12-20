#!/usr/bin/env python3
"""Build a Linux-protocol image from the audited current kernel build."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LAB = Path(__file__).resolve().parent
AUDITED = {
    "build/boot/kzip_stub.c.o": "6454039b343de70a263cdbf96f63d324cabf058adfcdb70616819905727b6141",
    "build/mem/bootmem.c.o": "fe6900b9d337207c18eb6a99cd5ae932b772304126a84b84bf653caa8482353d",
    "build/boot/linux_stub.asm.o": "884e847ab7dcd3feccf1805466331a37f76a3ed890f3852133e60af2b0b3eb67",
    "linker.stub.ld": "ebf617fdb49b71a787a8617ef4e65483ee882db63dca50247b023a5ad3140063",
}
INPUTS = {
    "mem/bootmem.c": "771071ced627bea594f966ac259b233acb420c149ed667f1047dafea0210ed3e",
    "inc/bootmem.h": "c127ef6e2378be29c41157f631f6b70ae1a16bcfd2bfbdafeb238bbb90d17fd7",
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
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="output image (must not already exist)")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build",
                        help="kernel build directory (default: repository build/)")
    args = parser.parse_args()
    output = args.output.absolute()
    build = args.build_dir.resolve()
    if output.exists() or output.is_symlink():
        raise SystemExit(f"STOP: output already exists: {output}")
    for tool in ("gcc", "ld", "nasm", "objcopy", "nm", "lz4"):
        if not shutil.which(tool):
            raise SystemExit(f"missing {tool}")
    stub = (build / "axonos.elf").read_bytes()
    payload = (build / "axonos.payload.elf").read_bytes()
    for name, digest in AUDITED.items():
        path = build / name[len("build/"):] if name.startswith("build/") else ROOT / name
        if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
            raise SystemExit(f"STOP: unaudited bootstrap input {name}")
    inputs = {name: (ROOT / name).read_bytes() for name in INPUTS}
    if any(hashlib.sha256(inputs[name]).hexdigest() != digest for name, digest in INPUTS.items()):
        raise SystemExit("STOP: bootmem inputs changed; snapshot must be re-audited")
    se, ss = elf(stub)
    pe, ps = elf(payload)
    sym = symbols(build / "axonos.elf")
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
    with tempfile.TemporaryDirectory(prefix=".linux-image-", dir=output.parent) as tmp:
        d = Path(tmp)
        run("ld", "-m", "elf_x86_64", "-z", "noexecstack", "-T", "linker.stub.ld",
            "-o", str(d / "relinked.elf"), str(build / "boot/linux_stub.asm.o"),
            str(build / "boot/kzip_stub.c.o"), str(build / "mem/bootmem.c.o"),
            str(build / "payload_blob.o"), cwd=ROOT)
        if (d / "relinked.elf").read_bytes() != stub:
            raise SystemExit("STOP: current ELF differs from independently relinked audited objects")
        print("Audited relink matches current ELF", flush=True)
        (d / "linux_handoff_manifest.h").write_text(manifest)
        (d / "stub.elf").write_bytes(stub)
        for name, content in inputs.items():
            (d / Path(name).name).write_bytes(content)
        (d / "blob.asm").write_text(
            'section .rodata\n global lab_stub_start,lab_stub_end\n'
            'lab_stub_start: incbin "stub.elf"\nlab_stub_end:\n'
            'section .note.GNU-stack noalloc noexec nowrite progbits\n')
        for src, name, fmt in ((LAB / "linux_boot_setup.asm", "setup", "bin"),
                               (LAB / "linux_boot_entry.asm", "entry.o", "elf32"),
                               (LAB / "linux_handoff_jump.asm", "jump.o", "elf32"),
                               (d / "blob.asm", "blob.o", "elf32")):
            run("nasm", "-f", fmt, str(src), "-o", str(d / name), cwd=d)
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
        candidate = d / "linux-image"
        with candidate.open("xb") as f:
            f.write(setup + raw + bytes(-len(raw) % 16))
            f.flush()
            os.fsync(f.fileno())
        # link is atomic and refuses to replace existing files (including symlinks).
        os.link(candidate, output)
        print(f"Built {output}", flush=True)


if __name__ == "__main__":
    main()
