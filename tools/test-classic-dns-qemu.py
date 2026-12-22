#!/usr/bin/env python3
"""Verify the lab's TCP DNS relay in an otherwise diskless guest."""
from pathlib import Path
import ipaddress
import os
import shlex
import sys

root = Path(__file__).resolve().parents[1]
runner = root / "tools/test-live-dns-direct-qemu.py"
upstream = "1.1.1.1"
native = "--native-tcp" in sys.argv
if native:
    sys.argv.remove("--native-tcp")
https = "--https" in sys.argv
if https:
    sys.argv.remove("--https")
if "--dns-tcp" in sys.argv:
    i = sys.argv.index("--dns-tcp")
    if i + 1 >= len(sys.argv):
        raise SystemExit("--dns-tcp requires an IPv4 address")
    upstream = str(ipaddress.IPv4Address(sys.argv[i + 1]))
    del sys.argv[i:i + 2]
os.environ["AXON_LAB_DNS_UPSTREAM"] = upstream
source = runner.read_text()
anchor = "nameserver 10.0.2.3\\\\noptions timeout:2 attempts:2"
assert source.count(anchor) == 1
source = source.replace(anchor, "nameserver 10.0.2.100\\\\noptions use-vc timeout:3 attempts:2")
anchor = '"-netdev", "user,id=n0", '
assert source.count(anchor) == 1
command = shlex.quote(sys.executable) + " " + shlex.quote(
    str(root / "tools/classic-x11-lab/dns-forward.py"))
if "," in command:
    raise SystemExit("helper path contains a comma")
source = source.replace(anchor,
    '"-netdev", "user,id=n0,guestfwd=tcp:10.0.2.100:53-cmd:' + command + '", ', 1)
source = source.replace("axon-live-dns-direct.pcap", "axon-classic-dns-tcp.pcap")
if https:
    anchor = 'echo "DNS_DIRECT GETENT_RC=$rc"\nif [ "$rc" -eq 0 ]; then'
    assert source.count(anchor) == 1
    source = source.replace(anchor,
        'echo "DNS_DIRECT GETENT_RC=$rc"\n'
        'if [ "$rc" -eq 0 ]; then\n'
        '    timeout 90 wget -q -O /dev/null https://deb.debian.org/debian/dists/trixie/Release || rc=$?\n'
        '    echo "DNS_DIRECT HTTPS_RC=$rc"\n'
        'fi\n'
        'if [ "$rc" -eq 0 ]; then', 1)
if native:
    anchor = '    namespace = {"__file__": str(runner), "__name__": "axon_direct_dns"}'
    assert source.count(anchor) == 1
    source = source.replace(anchor,
        '    source = source.replace(" linux /boot/kernel axon.init=systemd", '
        '" linux /boot/kernel axon.init=systemd dns.tcp_native=1", 1)\n' + anchor, 1)
namespace = {"__file__": str(runner), "__name__": "axon_classic_dns_test"}
exec(compile(source, str(runner), "exec"), namespace)
