#!/usr/bin/env python3
"""Verify LiveCD symlinks through guest syscalls in a diskless disposable VM."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
image = root / "build/axonos.sfs"
runner = root / "tools/shared-anon-lab/run.py"
with tempfile.TemporaryDirectory(prefix="axon-guest-symlinks-", dir="/tmp/opencode") as tmp:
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
            if relative.split("/")[1] in ("dev", "proc", "sys", "run", "tmp", "opt"):
                continue
            # Boot explicitly replaces these paths in the RAM upper.
            if relative in ("/etc/os-release", "/etc/default/locale",
                            "/etc/environment", "/etc/hosts", "/etc/host.conf",
                            "/etc/services", "/etc/profile", "/etc/issue",
                            "/etc/securetty", "/etc/motd", "/etc/conf.d/rc",
                            "/etc/profile.d/locale.sh", "/root/.profile"):
                continue
            target = os.readlink(path)
            links.append((relative, target))
    if not links:
        raise RuntimeError("no symlinks in source image")
    manifest = bytearray()
    for path, target in links:
        p, t = os.fsencode(path), os.fsencode(target)
        if len(p) >= 4096 or len(t) >= 4096:
            raise RuntimeError(f"symlink exceeds guest test limits: {path!r}")
        manifest += len(p).to_bytes(2, "little") + len(t).to_bytes(2, "little") + p + t
    if len(manifest) > 1024 * 1024:
        raise RuntimeError("symlink manifest exceeds guest test limit")
    (extracted / "axon-link-manifest").write_bytes(manifest)
    guest = work / "guest.c"
    guest.write_text(r'''
#include <stddef.h>
static long call3(long n, long a, long b, long c) {
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
    return result;
}
static long call6(long n, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(n), "D"(a), "S"(b), "d"(c),
                     "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return result;
}
static size_t len(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static void say(const char *s) { (void)call3(1, 1, (long)s, len(s)); }
__attribute__((force_align_arg_pointer)) void _start(void) {
    long console = call3(2, (long)"/dev/console", 2, 0);
    if (console >= 0) (void)call3(33, console, 1, 0);
    long fd = call3(2, (long)"/axon-link-manifest", 0, 0);
    long address = call6(9, 0, 1024 * 1024, 3, 0x22, -1, 0);
    if (fd < 0 || address < 0) goto fail;
    unsigned char *data = (unsigned char *)address;
    size_t size = 0;
    while (size < 1024 * 1024) {
        long n = call3(0, fd, (long)(data + size), 1024 * 1024 - size);
        if (n < 0) goto fail;
        if (!n) break;
        size += (size_t)n;
    }
    if (size == 1024 * 1024) goto fail;
    (void)call3(3, fd, 0, 0);
    for (size_t i = 0; i < size;) {
        if (size - i < 4) goto fail;
        size_t path_len = data[i] | ((size_t)data[i + 1] << 8);
        size_t expected = data[i + 2] | ((size_t)data[i + 3] << 8);
        i += 4;
        if (path_len >= 4096 || expected >= 4096 || path_len + expected > size - i)
            goto fail;
        char path[4096];
        char buffer[4096];
        for (size_t j = 0; j < path_len; j++) path[j] = data[i + j];
        path[path_len] = 0;
        long n = call3(89, (long)path, (long)buffer, sizeof(buffer));
        if (n < 0 || (size_t)n != expected) {
            say("bad symlink: "); say(path); say("\n");
            goto fail;
        }
        for (size_t j = 0; j < expected; j++) {
            if ((unsigned char)buffer[j] != data[i + path_len + j]) {
                say("bad target: "); say(path); say("\n");
                goto fail;
            }
        }
        i += path_len + expected;
    }
    say("SHARED_LAB PASS\n");
    (void)call3(60, 0, 0, 0);
fail:
    say("SHARED_LAB FAIL symlink walk\n");
    (void)call3(60, 1, 0, 0);
    for (;;) __asm__ volatile("pause");
}
''')
    source = runner.read_text()
    source = source.replace('HERE / "guest.c"', repr(str(guest)))
    anchor = '        init.parent.mkdir(parents=True)\n'
    assert source.count(anchor) == 1
    source = source.replace(anchor,
        '        shutil.move(' + repr(str(extracted)) + ', out / "root")\n', 1)
    # The source copy contains the actual executable; replace only our private copy.
    anchor = '        subprocess.run(["cc", "-nostdlib",'
    assert source.count(anchor) == 1
    source = source.replace(anchor, '        init.unlink()\n' + anchor, 1)
    line = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
    assert source.count(line) == 1
    source = source.replace(line, "")
    print(f"Testing {len(links)} symlinks from a disposable LiveCD copy", flush=True)
    namespace = {"__file__": str(runner), "__name__": "axon_guest_symlink_walk"}
    exec(compile(source, str(runner), "exec"), namespace)
    raise SystemExit(namespace["main"]())
