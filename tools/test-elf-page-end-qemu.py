#!/usr/bin/env python3
"""Boot an ELF with an unaligned PT_LOAD ending exactly on a page boundary."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text()
source = source.replace('HERE / "guest.c"', 'HERE / "elf-page-end-guest.c"')
anchor = '                        "-Wall", "-Wextra", "-Werror", str(HERE / "elf-page-end-guest.c"),'
assert source.count(anchor) == 1
source = source.replace(anchor,
    '                        "-Wl,-T," + str(HERE / "elf-page-end.ld"),\n' + anchor, 1)
anchor = '        boot = out / "iso/boot"\n'
assert source.count(anchor) == 1
source = source.replace(anchor, '''        import struct
        image = init.read_bytes()
        phoff = struct.unpack_from("<Q", image, 32)[0]
        phentsize, phnum = struct.unpack_from("<HH", image, 54)
        segments = [struct.unpack_from("<IIQQQQQQ", image, phoff + i * phentsize)
                    for i in range(phnum)]
        assert any(p[0] == 1 and p[5] == p[6] and p[5] & 4095
                   and (p[3] + p[5]) % 4096 == 0 for p in segments), segments
''' + anchor, 1)
anchor = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(anchor) == 1
source = source.replace(anchor, "", 1)
namespace = {"__file__": str(runner), "__name__": "axon_elf_page_end"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
