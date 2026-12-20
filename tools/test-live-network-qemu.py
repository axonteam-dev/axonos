#!/usr/bin/env python3
"""Inspect LiveCD systemd networking in a diskless QEMU user network."""
from pathlib import Path
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading

root = Path(__file__).resolve().parents[1]
runner = root / "tools/shared-anon-lab/run.py"
local_dns = "--local-dns" in sys.argv
if local_dns and os.environ.get("AXON_NETWORK_TEST_NS") != "1":
    env = dict(os.environ, AXON_NETWORK_TEST_NS="1")
    os.execvpe("unshare", ["unshare", "-Urnm", sys.executable, *sys.argv], env)
if local_dns:
    sys.argv.remove("--local-dns")
image = root / "build/axonos.sfs"
if "--image" in sys.argv:
    i = sys.argv.index("--image")
    if i + 1 >= len(sys.argv):
        raise SystemExit("--image requires a SquashFS path")
    image = Path(sys.argv[i + 1]).resolve()
    del sys.argv[i:i + 2]
if not image.is_file():
    raise SystemExit(f"missing SquashFS image: {image}")
with_udev = "--with-udev" in sys.argv
if with_udev:
    sys.argv.remove("--with-udev")
if with_udev and local_dns:
    raise SystemExit("--with-udev requires external networking; use a prebuilt image with --local-dns")
use_kvm = "--kvm" in sys.argv
if use_kvm:
    sys.argv.remove("--kvm")
with tempfile.TemporaryDirectory(prefix="axon-live-network-", dir="/tmp/opencode") as tmp:
    if local_dns:
        subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
        server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        server.bind(("127.0.0.1", 53))
        resolver = Path(tmp) / "host-resolv.conf"
        resolver.write_text("nameserver 127.0.0.1\n")
        # unshare created a private mount namespace: this does not change the
        # host resolver, only the resolver read by this QEMU process.
        subprocess.run(["mount", "--bind", str(resolver), "/etc/resolv.conf"], check=True)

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
    extracted = Path(tmp) / "root"
    result = subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                             "-d", str(extracted), str(image)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    warnings = result.stderr.splitlines()
    allowed = ("root/var/cache/apt/archives/partial",
               "root/var/lib/apt/lists/partial")
    if result.returncode and not (local_dns and result.returncode == 2 and warnings
            and all(line.startswith("set_attributes: failed to change uid and gids on ")
                    and any(path in line for path in allowed) for line in warnings)):
        raise RuntimeError(f"unsquashfs failed ({result.returncode}): {result.stderr}")
    if with_udev:
        # Install only into the private extracted tree, using host DNS during
        # package acquisition; the guest receives its original resolver link.
        resolver = extracted / "etc/resolv.conf"
        original_resolver = os.readlink(resolver)
        resolver.unlink()
        shutil.copyfile("/etc/resolv.conf", resolver)
        policy = extracted / "usr/sbin/policy-rc.d"
        if policy.exists() or policy.is_symlink():
            raise RuntimeError("unexpected policy-rc.d in disposable image")
        policy.write_text("#!/bin/sh\nexit 101\n")
        policy.chmod(0o755)
        apt = ["unshare", "-Ur", "chroot", str(extracted), "/usr/bin/apt-get",
               "-o", "APT::Sandbox::User=root", "-o", "APT::Sandbox::Seccomp=false",
               "-o", "APT::Update::Error-Mode=any"]
        env = dict(os.environ, DEBIAN_FRONTEND="noninteractive", LC_ALL="C")
        subprocess.run(apt + ["update"], check=True, env=env)
        subprocess.run(apt + ["-y", "--no-install-recommends", "install", "udev"],
                       check=True, env=env)
        policy.unlink()
        resolver.unlink()
        resolver.symlink_to(original_resolver)
        if not (extracted / "usr/lib/systemd/systemd-udevd").is_file():
            raise RuntimeError("udev installation did not provide its daemon")
    script = extracted / "usr/bin/axon-network-diagnostic"
    script.write_text("""#!/bin/sh
exec </dev/console >/dev/console 2>&1
echo 'NETWORK_LAB BEGIN'
ip addr
ip route
ls -l /etc/resolv.conf /run/systemd/resolve/resolv.conf
cat /etc/resolv.conf
systemctl --no-pager --full status systemd-networkd.service systemd-resolved.service
timeout 15 getent ahostsv4 deb.debian.org
rc=$?
echo "NETWORK_LAB GETENT_RC=$rc"
if [ "$rc" -eq 0 ]; then
    echo 'SHARED_LAB PASS'
else
    echo 'SHARED_LAB FAIL DNS resolution'
fi
""")
    script.chmod(0o755)
    units = extracted / "etc/systemd/system"
    (units / "axon-network-diagnostic.service").write_text("""[Unit]
Description=Disposable live network diagnostic
After=systemd-networkd.service systemd-resolved.service
[Service]
Type=oneshot
ExecStart=/usr/bin/axon-network-diagnostic
[Install]
WantedBy=multi-user.target
""")
    (units / "multi-user.target.wants/axon-network-diagnostic.service").symlink_to(
        "../axon-network-diagnostic.service")
    source = runner.read_text()
    if use_kvm:
        anchor = '"q35,accel=tcg"'
        assert source.count(anchor) == 1
        source = source.replace(anchor, '"q35,accel=kvm"', 1)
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
        '"-nic", "user,model=e1000", "-no-reboot", "-no-shutdown"', 1)
    namespace = {"__file__": str(runner), "__name__": "axon_live_network"}
    exec(compile(source, str(runner), "exec"), namespace)
    raise SystemExit(namespace["main"]())
