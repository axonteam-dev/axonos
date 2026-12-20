#!/usr/bin/env python3
"""Compare every accessible SquashFS symlink with an extracted image."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
image = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else root / "build/axonos.sfs"
if not image.is_file():
    raise SystemExit(f"missing image: {image}")

with tempfile.TemporaryDirectory(prefix="axon-squashfs-links-", dir="/tmp/opencode") as tmp:
    work = Path(tmp)
    extracted = work / "root"
    subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                    "-d", str(extracted), str(image)], check=True,
                   stdout=subprocess.DEVNULL)
    links = []
    for parent, directories, files in os.walk(extracted, followlinks=False):
        for name in directories + files:
            path = Path(parent) / name
            if not path.is_symlink():
                continue
            relative = "/" + str(path.relative_to(extracted))
            target = os.readlink(path)
            if any(c in relative or c in target for c in "\t\n\r"):
                raise RuntimeError(f"unsupported control character in {relative!r}")
            links.append((relative, target))
    manifest = work / "symlinks.tsv"
    manifest.write_text("".join(f"{path}\t{target}\n" for path, target in links))
    runner = root / "tools/test-squashfs-read.py"
    source = runner.read_text()
    anchor = "    test_usr_merge(s, atoi(argv[2]));"
    assert source.count(anchor) == 1
    c_path = json.dumps(str(manifest))
    check = r'''
    {
        FILE *manifest = fopen(MANIFEST_PATH, "r"); assert(manifest);
        char line[8192];
        unsigned checked = 0;
        while (fgets(line, sizeof(line), manifest)) {
            char *tab = strchr(line, '\t'), *end = strchr(line, '\n');
            assert(tab && end); *tab++ = 0; *end = 0;
            struct squashfs_inode_info link;
            memset(&link, 0, sizeof(link));
            if (sq_path_to_inode(s, line, &link) != 0) {
                fprintf(stderr, "cannot resolve symlink inode: %s\n", line);
                abort();
            }
            if ((link.type != SQUASHFS_SYMLINK_TYPE &&
                 link.type != SQUASHFS_LSYMLINK_TYPE) ||
                !link.symlink || strcmp(link.symlink, tab)) {
                fprintf(stderr, "mismatched symlink: %s\n", line);
                abort();
            }
            sq_inode_info_free(&link);
            checked++;
        }
        fclose(manifest);
        printf("PASS: %u symlink inodes match the extracted image\n", checked);
    }
'''.replace("MANIFEST_PATH", c_path)
    source = source.replace(anchor, anchor + "\n" + check, 1)
    old_argv = sys.argv
    try:
        sys.argv = [str(runner), "--image", str(image), "--check-usr-merge"]
        namespace = {"__file__": str(runner), "__name__": "axon_squashfs_symlink_walk"}
        exec(compile(source, str(runner), "exec"), namespace)
    finally:
        sys.argv = old_argv
