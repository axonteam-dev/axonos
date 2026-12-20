#!/usr/bin/env python3
"""Exercise ext2 statfs against real filesystem images and allocation."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
test = (root / "tools/test-ext2-real-write.py").read_text()
test = test.replace('root = Path(__file__).resolve().parents[1]', f'root = Path({str(root)!r})', 1)
anchor = '    assert(ext2_create("/axon-test", &file) == 0 && file);'
assert test.count(anchor) == 1
test = test.replace(anchor, r'''
    struct ext2_statfs_info initial, after;
    assert(ext2_statfs(&initial) == 0);
    assert(initial.block_size == g_ext2->block_size);
    assert(initial.blocks < g_ext2->sb.s_blocks_count);
    assert(initial.free_blocks == g_ext2->sb.s_free_blocks_count);
    assert(initial.free_files == g_ext2->sb.s_free_inodes_count);
    assert(initial.available_blocks ==
           (initial.free_blocks > g_ext2->sb.s_r_blocks_count ?
            initial.free_blocks - g_ext2->sb.s_r_blocks_count : 0));
''' + anchor + r'''
    assert(ext2_statfs(&after) == 0);
    assert(after.free_files + 1 == initial.free_files);
''', 1)
exec(compile(test, str(root / "tools/test-ext2-real-write.py"), "exec"))
print("PASS: ext2 statfs reports image geometry and live group counters")
