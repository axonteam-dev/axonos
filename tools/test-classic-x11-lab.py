#!/usr/bin/env python3
"""Host-only checks for the disposable classic X11 lab helpers."""
from pathlib import Path
import os
import re
import socket
import subprocess
import tempfile
import threading

root = Path(__file__).resolve().parents[1]
lab = root / "tools/classic-x11-lab"


def exact(conn, n):
    data = b""
    while len(data) < n:
        part = conn.recv(n - len(data))
        if not part:
            raise RuntimeError("unexpected EOF")
        data += part
    return data


with tempfile.TemporaryDirectory(prefix="axon-x11-lab-test-", dir="/tmp/opencode") as tmp:
    work = Path(tmp)
    path = str(work / "X0")
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(path)
    server.listen(1)
    errors = []

    def fake_x11():
        try:
            conn, _ = server.accept()
            with conn:
                assert exact(conn, 12) == b"l\0\x0b\0" + bytes(8)
                conn.sendall(b"\x01\0\x0b\0\0\0\x01\0" + bytes(4))
                for i in range(100):
                    assert exact(conn, 4) == b"\x2b\0\x01\0"
                    conn.sendall(b"\x01\0" + (i + 1).to_bytes(2, "little") + bytes(28))
        except Exception as exc:
            errors.append(exc)

    worker = threading.Thread(target=fake_x11, daemon=True)
    worker.start()
    exe = work / "rtt"
    subprocess.run(["cc", "-nostdlib", "-static", "-no-pie", "-O2",
                    "-ffreestanding", "-fno-stack-protector", "-fcf-protection=none",
                    "-Wall", "-Wextra", "-Werror", f'-DAXON_X11_SOCKET="{path}"',
                    str(lab / "x11-rtt.c"), "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
    worker.join(timeout=3)
    server.close()
    assert not worker.is_alive() and not errors, errors
    assert result.returncode == 0, (result.stdout, result.stderr)
    assert re.search(r"RTT_US samples=100 mean=\d+ p50=\d+ p95=\d+ max=\d+", result.stdout)

    dns = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    dns.bind(("127.0.0.1", 0))
    dns.listen(1)
    port = dns.getsockname()[1]
    query = bytes(range(12))
    reply = bytes(reversed(range(12)))
    dns_errors = []

    def fake_dns():
        try:
            conn, _ = dns.accept()
            with conn:
                assert exact(conn, 14) == b"\0\x0c" + query
                conn.sendall(b"\0\x0c" + reply)
        except Exception as exc:
            dns_errors.append(exc)

    worker = threading.Thread(target=fake_dns, daemon=True)
    worker.start()
    code = ("import socket,runpy; original=socket.create_connection; "
            f"socket.create_connection=lambda a,timeout: original(('127.0.0.1',{port}),timeout); "
            f"runpy.run_path({str(lab / 'dns-forward.py')!r},run_name='__main__')")
    env = dict(os.environ, AXON_LAB_DNS_UPSTREAM="127.0.0.1")
    result = subprocess.run(["python3", "-c", code], input=b"\0\x0c" + query,
                            capture_output=True, timeout=15, env=env)
    worker.join(timeout=3)
    dns.close()
    assert not worker.is_alive() and not dns_errors, dns_errors
    assert result.returncode == 0 and result.stdout == b"\0\x0c" + reply

for script in ("guest.sh", "session.sh", "pty-probe.sh"):
    subprocess.run(["sh", "-n", str(lab / script)], check=True)
guest = (lab / "guest.sh").read_text()
assert "APT::Update::Error-Mode=any" in guest
assert "--reinstall --no-install-recommends" in guest
assert "apt_desktop --download-only" in guest and "apt_desktop --no-download" in guest
assert "[ -r /usr/share/X11/xkb/rules/base ]" in guest
assert "xserver-xorg-video-fbdev" in guest and " twm xterm x11-apps" in guest
assert "xfce" not in guest.lower()
assert "LIBGL_ALWAYS_SOFTWARE=1" in guest
measure = guest[guest.index("measure_session() {"):guest.index("\nif measure_session; then")]
check = measure + """
timeout() { return 1; }
if measure_session; then exit 1; else echo METRIC_FAILED_SESSION_CONTINUES; fi
echo SESSION_STILL_RUNNING
"""
result = subprocess.run(["sh", "-c", check], capture_output=True, text=True, timeout=5)
assert result.returncode == 0
assert "METRIC_FAILED_SESSION_CONTINUES" in result.stdout
assert "SESSION_STILL_RUNNING" in result.stdout
assert "|| fail x11_rtt" not in guest
assert 'X11_LAB FAIL x11_roundtrip' not in (lab / "x11-rtt.c").read_text()
config = (lab / "xorg.conf").read_text()
assert 'Load "glx"' in config and 'Disable "glx"' not in config
twm = (lab / "twmrc").read_text()
assert 'Button1 = : root : f.menu "main"' in twm
assert 'Button3 = : root : f.menu "main"' in twm
assert 'menu "main"' in twm and '"Terminal" f.exec "xterm &"' in twm
for font in ("TitleFont", "MenuFont", "ResizeFont", "IconFont", "IconManagerFont"):
    assert f'{font} "fixed"' in twm
assert "LC_ALL=C /usr/bin/twm &" in (lab / "session.sh").read_text()
defaults = (lab / "Xdefaults").read_text()
assert "XTerm*background: black" in defaults and "XTerm*foreground: white" in defaults
assert 'DISPLAY="${DISPLAY:-:0}"' in (lab / "session.sh").read_text()
assert '("Xdefaults", "root/.Xdefaults")' in (lab / "run.py").read_text()
prebuilt = (lab / "build-prebuilt.py").read_text()
assert all(pkg in prebuilt for pkg in ("mesa-utils", "libgl1-mesa-dri", "libglx-mesa0"))
print("PASS: classic X11 probe protocol and guest script")
