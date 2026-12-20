#!/usr/bin/env python3
"""Probe DNS without systemd on a private diskless LiveCD copy."""
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import os

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
pcap = Path("/tmp/opencode/axon-live-dns-direct.pcap")
local_dns = "--local-dns" in sys.argv
if local_dns:
    if os.environ.get("AXON_PRIVATE_DNS_NS") != "1":
        env = dict(os.environ, AXON_PRIVATE_DNS_NS="1")
        os.execvpe("unshare", ["unshare", "-Urn", sys.executable, *sys.argv], env)
    sys.argv.remove("--local-dns")
    # Run this mode in a private user+network namespace; bind must never
    # interfere with a host DNS service.
    server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    server.bind(("127.0.0.1", 53))
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)

    def serve_dns():
        while True:
            packet, peer = server.recvfrom(4096)
            if len(packet) < 17:
                continue
            i = 12
            while i < len(packet) and packet[i]:
                i += 1 + packet[i]
            i += 1
            if i + 4 > len(packet):
                continue
            question = packet[12:i + 4]
            qtype = struct.unpack_from("!H", packet, i)[0]
            answer = (b"\xc0\x0c" + struct.pack("!HHIH", 1, 1, 60, 4)
                      + bytes((192, 0, 2, 42))) if qtype == 1 else b""
            header = packet[:2] + struct.pack("!HHHHH", 0x8180, 1,
                                               int(bool(answer)), 0, 0)
            server.sendto(header + question + answer, peer)

    threading.Thread(target=serve_dns, daemon=True).start()
with tempfile.TemporaryDirectory(prefix="axon-live-dns-direct-", dir="/tmp/opencode") as tmp:
    extracted = Path(tmp) / "root"
    result = subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                             "-d", str(extracted), str(root / "build/axonos.sfs")],
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    # In a one-UID user namespace only the two APT cache owners are unmapped.
    # They are irrelevant to this read-only DNS test; reject all other errors.
    warnings = result.stderr.splitlines()
    allowed = ("root/var/cache/apt/archives/partial",
               "root/var/lib/apt/lists/partial")
    if result.returncode and not (local_dns and result.returncode == 2 and warnings
            and all(line.startswith("set_attributes: failed to change uid and gids on ")
                    and any(path in line for path in allowed) for line in warnings)):
        raise RuntimeError(f"unsquashfs failed ({result.returncode}): {result.stderr}")
    init = extracted / "usr/lib/systemd/systemd"
    init.unlink()
    script = """#!/bin/sh
export PATH=/usr/sbin:/usr/bin:/sbin:/bin LC_ALL=C
exec </dev/console >/dev/console 2>&1
echo 'DNS_DIRECT START'
ip link set eth0 up
ip addr add 10.0.2.15/24 dev eth0
ip route add default via 10.0.2.2 dev eth0
rm -f /etc/resolv.conf
printf 'nameserver 10.0.2.3\\noptions timeout:2 attempts:2\\n' > /etc/resolv.conf
ip addr
ip route
timeout 60 getent ahostsv4 deb.debian.org
rc=$?
echo "DNS_DIRECT GETENT_RC=$rc"
if [ "$rc" -eq 0 ]; then
    echo 'SHARED_LAB PASS'
else
    echo 'SHARED_LAB FAIL DNS resolution'
fi
"""
    if local_dns:
        script = script.replace("nameserver 10.0.2.3", "nameserver 10.0.2.2")
    init.write_text(script)
    init.chmod(0o755)
    source = runner.read_text()
    anchor = '        init.parent.mkdir(parents=True)\n'
    assert source.count(anchor) == 1
    source = source.replace(anchor,
        '        shutil.move(' + repr(str(extracted)) + ', out / "root")\n'
        '        init = out / "diagnostic-unused"\n', 1)
    anchor = '        shutil.copyfile(ROOT / "build/axonos.sfs", boot / "initfs.sfs")\n'
    assert source.count(anchor) == 1
    source = source.replace(anchor, "", 1)
    anchor = '"-nic", "none", "-no-reboot", "-no-shutdown"'
    assert source.count(anchor) == 1
    source = source.replace(anchor,
        '"-netdev", "user,id=n0", "-device", "e1000,netdev=n0", '
        '"-object", "filter-dump,id=cap,netdev=n0,file=' + str(pcap) + '", '
        '"-no-reboot", "-no-shutdown"', 1)
    namespace = {"__file__": str(runner), "__name__": "axon_direct_dns"}
    exec(compile(source, str(runner), "exec"), namespace)
    raise SystemExit(namespace["main"]())
