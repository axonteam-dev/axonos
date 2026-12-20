#!/usr/bin/env python3
"""Verify malformed SquashFS symlink metadata fails without a giant kmalloc."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
source = runner.read_text()
source = source.replace('HERE / "guest.c"', 'HERE / "squashfs-bad-symlink-guest.c"')
line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
assert source.count(line) == 1
source = source.replace(line, "")
anchor = '        subprocess.run(["mksquashfs", str(out / "root"),'
assert source.count(anchor) == 1
source = source.replace(anchor,
    '        (out / "root/badlink").symlink_to("AXON_BAD_SYMLINK_SENTINEL_3b764f")\n' + anchor, 1)
source = source.replace('"-noappend", "-comp", "gzip", "-processors", "1"]',
                        '"-noappend", "-noI", "-comp", "gzip", "-processors", "1"]', 1)
anchor = '        shutil.copyfile(args.kernel, boot / "kernel")\n'
assert source.count(anchor) == 1
mutate = '''        image_path = boot / "initfs.sfs"
        image = bytearray(image_path.read_bytes())
        marker = b"AXON_BAD_SYMLINK_SENTINEL_3b764f"
        assert image.count(marker) == 1
        at = image.index(marker)
        assert int.from_bytes(image[at - 4:at], "little") == len(marker)
        image[at - 4:at] = (0x9c000000).to_bytes(4, "little")
        image_path.write_bytes(image)
'''
source = source.replace(anchor, mutate + anchor, 1)
source = source.replace(
    'if b"SHARED_LAB PASS\\n" in data:',
    'if b"SHARED_LAB PASS\\n" in data and b"heap OOM:" not in data:', 1)
source = source.replace(
    'if b"SHARED_LAB FAIL " in data:',
    'if b"SHARED_LAB FAIL " in data or b"heap OOM:" in data:', 1)
namespace = {"__file__": str(runner), "__name__": "axon_bad_symlink_guest"}
exec(compile(source, str(runner), "exec"), namespace)
raise SystemExit(namespace["main"]())
