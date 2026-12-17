#!/usr/bin/env python3
"""newfstatat must not erase NOFOLLOW for shared-library symlinks."""
from pathlib import Path

source = (Path(__file__).resolve().parents[1] /
          "syscall/dispatch/syscall_dispatch.c").read_text()
start = source.index("case SYS_newfstatat:")
end = source.index("case SYS_statx:", start)
case = source[start:end]
assert "path_is_shared_library" not in case
assert "flags &= ~AT_SYMLINK_NOFOLLOW" not in case
assert "(flags & AT_SYMLINK_NOFOLLOW) ? vfs_lstat(path, &st) : vfs_stat(path, &st)" in case
print("PASS: newfstatat preserves NOFOLLOW for all names")
