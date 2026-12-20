#!/usr/bin/env python3
"""A successful ext2 create returns its new inode without a second path walk."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
test = (root / "tools/test-ext2-real-write.py").read_text()
test = test.replace('root = Path(__file__).resolve().parents[1]', f'root = Path({str(root)!r})', 1)
anchor = 'vfs = (root / "fs/fs.c").read_text()'
assert test.count(anchor) == 1
test = test.replace(anchor, r'''
walk = "static int e2_walk(struct ext2_mount *m, const char *rel, uint32_t *ino, struct ext2_inode *out) {"
assert source.count(walk) == 1
source = source.replace(walk, "static unsigned e2_test_walks;\n" + walk + "\n    e2_test_walks++;", 1)
''' + anchor, 1)
anchor = '    assert(ext2_create("/axon-test", &file) == 0 && file);'
assert test.count(anchor) == 1
test = test.replace(anchor, '    e2_test_walks = 0;\n' + anchor +
                    '\n    assert(e2_test_walks == 1);', 1)
exec(compile(test, str(root / "tools/test-ext2-real-write.py"), "exec"))
print("PASS: ext2 create returns its inode without reopening the new path")
