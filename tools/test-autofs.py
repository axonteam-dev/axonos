#!/usr/bin/env python3
"""Run host-side autofs ABI, options, and request-core tests."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
cases = (
    ("proto", ["tools/test-autofs-proto.c", "fs/virt/autofs_proto.c"]),
    ("core", ["tools/test-autofs-core.c", "fs/virt/autofs.c",
              "fs/virt/autofs_proto.c"]),
    ("concurrency", ["tools/test-autofs-concurrency.c", "fs/virt/autofs.c",
                     "fs/virt/autofs_proto.c"]),
    ("mount-runtime", ["tools/test-autofs-mount-runtime.c",
                       "fs/virt/autofs_mount.c", "fs/virt/autofs.c",
                       "fs/virt/autofs_proto.c"]),
    ("wait", ["tools/test-autofs-wait.c", "fs/virt/autofs_wait.c"]),
    ("instance", ["tools/test-autofs-instance.c", "fs/virt/autofs_instance.c",
                  "fs/virt/autofs_mount.c", "fs/virt/autofs.c",
                  "fs/virt/autofs_proto.c", "fs/virt/mount_deferred.c"]),
    ("vfs", ["tools/test-autofs-vfs.c", "fs/virt/autofs_vfs.c"]),
    ("deferred", ["tools/test-mount-deferred.c", "fs/virt/mount_deferred.c"]),
    ("options", ["tools/test-autofs-options.c", "fs/virt/autofs_options.c"]),
    ("ioctl", ["tools/test-autofs-ioctl.c"]),
    ("ioctl-validation", ["tools/test-autofs-ioctl-validation.c",
                          "fs/virt/autofs_ioctl.c"]),
)

with tempfile.TemporaryDirectory(prefix="axon-autofs-", dir="/tmp/opencode") as tmp:
    for name, sources in cases:
        output = Path(tmp) / name
        command = ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                   "-pthread", "-DAUTOFS_PROTOCOL=1", "-Iinc", *sources,
                   "-o", str(output)]
        subprocess.run(command, cwd=root, check=True)
        subprocess.run([str(output)], check=True)
