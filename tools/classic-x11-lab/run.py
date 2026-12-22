#!/usr/bin/env python3
"""Install and measure a classic twm desktop in a disposable diskless VM."""
import argparse
import importlib.util
import ipaddress
import os
from pathlib import Path
import selectors
import shlex
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("axon_copy_lab", ROOT / "tools/installer-copy-lab/run.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)


def fixture_path(root, relative):
    """Do not follow image-provided links when modifying the extracted copy."""
    path = root / relative
    for part in (path, *path.parents):
        if part == root:
            break
        if part.is_symlink():
            raise RuntimeError(f"refusing symlink in test fixture: {part}")
    return path


def automatic_tcp_resolver():
    """Use TCP only if the host explicitly requests it and a resolver accepts it."""
    lines = Path("/etc/resolv.conf").read_text().splitlines()
    if not any("use-vc" in line.split() for line in lines if line.startswith("options")):
        return None
    for line in lines:
        fields = line.split()
        if len(fields) < 2 or fields[0] != "nameserver":
            continue
        try:
            address = str(ipaddress.IPv4Address(fields[1]))
            with socket.create_connection((address, 53), timeout=2):
                return address
        except (ValueError, OSError):
            continue
    return None


def run():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel", type=Path, default=ROOT / "build/axon")
    p.add_argument("--sfs", type=Path, default=ROOT / "build/axonos.sfs",
                   help="console LiveCD SquashFS with systemd, networkd and udev")
    p.add_argument("--memory", type=int, default=4096, help="guest MiB (default 4096)")
    p.add_argument("--max-ram-below-4g", type=int, metavar="MIB",
                   help="experimental QEMU memory-layout limit in MiB")
    p.add_argument("--machine", choices=("q35", "pc"), default="q35",
                   help="QEMU chipset (default q35; pc is experimental)")
    p.add_argument("--timeout", type=int, default=3600, help="host seconds (default 3600)")
    p.add_argument("--log", type=Path, help="new serial log path; never overwritten")
    p.add_argument("--dns-tcp", metavar="IP", help="forward guest DNS over TCP to this host resolver")
    p.add_argument("--exit-on-result", action="store_true",
                   help="stop the disposable VM after successful metrics")
    p.add_argument("--pty-probe", action="store_true",
                   help="run a short systemd PTY diagnostic instead of installing X11")
    p.add_argument("--trace-xterm-pty", action="store_true",
                   help="enable bounded xterm /dev open tracing in a supporting kernel")
    p.add_argument("--glx-test", action="store_true",
                   help="run a bounded software-GLX test without Firefox")
    p.add_argument("--export-iso", type=Path,
                   help="build a new test ISO without starting QEMU")
    args = p.parse_args()
    if not args.kernel.is_file() or not args.sfs.is_file() or args.memory < 2048 or args.timeout < 1:
        p.error("kernel and SFS must exist, memory >= 2048 MiB and timeout > 0")
    if args.max_ram_below_4g is not None and not 1 <= args.max_ram_below_4g <= 4096:
        p.error("--max-ram-below-4g must be between 1 and 4096 MiB")
    if not args.export_iso and not (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
        p.error("a visible graphical display is required")
    if args.export_iso and args.export_iso.exists():
        p.error("refusing to overwrite an existing ISO")
    if args.log and args.log.exists():
        p.error("refusing to overwrite an existing log")
    try:
        resolver = None if args.export_iso else (
            str(ipaddress.IPv4Address(args.dns_tcp)) if args.dns_tcp else automatic_tcp_resolver())
    except (ValueError, OSError) as exc:
        p.error(f"invalid DNS configuration: {exc}")
    with tempfile.TemporaryDirectory(prefix="axon-classic-x11-", dir="/tmp/opencode") as tmp:
        work = Path(tmp)
        root = work / "root"
        subprocess.run(["unsquashfs", "-no-progress", "-processors", "2",
                        "-d", str(root), str(args.sfs.resolve())],
                       check=True, stdout=subprocess.DEVNULL)
        if not (root / "usr/bin/udevadm").is_file():
            raise RuntimeError("LiveCD lacks udev; build a console image with udev first")
        for src, dst in ((("pty-probe.sh" if args.pty_probe else "guest.sh"), "usr/local/sbin/axon-classic-x11-lab"),
                         ("session.sh", "usr/local/bin/axon-classic-session"),
                         ("xorg.conf", "etc/X11/axon-classic-lab.conf"),
                         ("twmrc", "root/.twmrc"),
                         ("Xdefaults", "root/.Xdefaults")):
            target = fixture_path(root, dst)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(HERE / src, target)
            if src.endswith(".sh"):
                target.chmod(0o755)
        fixture_path(root, "etc/axon-classic-x11-lab").write_text("disposable test only\n")
        if args.glx_test:
            fixture_path(root, "etc/axon-classic-glx-test").write_text("test only\n")
        if resolver:
            fixture_path(root, "etc/axon-classic-x11-dns-tcp").write_text("10.0.2.100\n")
        rtt = fixture_path(root, "usr/local/bin/axon-x11-rtt")
        perf = fixture_path(root, "usr/local/bin/axon-startup-perf")
        loadsample = fixture_path(root, "usr/local/bin/axon-load-sample")
        nullprobe = fixture_path(root, "usr/local/bin/axon-null-probe")
        usernsprobe = fixture_path(root, "usr/local/bin/axon-userns-probe")
        subprocess.run(["cc", "-nostartfiles", "-no-pie", "-march=x86-64", "-mno-avx",
                        "-O2", "-Wall", "-Wextra", "-Werror",
                        str(HERE / "pty-probe-start.S"),
                        str(HERE / "load-sample.c"), "-o", str(loadsample)], check=True)
        subprocess.run(["cc", "-nostartfiles", "-no-pie", "-march=x86-64", "-mno-avx",
                        "-O2", "-Wall", "-Wextra", "-Werror",
                        str(HERE / "pty-probe-start.S"),
                        str(HERE / "userns-probe.c"), "-o", str(usernsprobe)], check=True)
        subprocess.run(["cc", "-nostartfiles", "-no-pie", "-march=x86-64", "-mno-avx",
                        "-O2", "-Wall", "-Wextra", "-Werror",
                        str(HERE / "pty-probe-start.S"),
                        str(HERE / "null-probe.c"), "-o", str(nullprobe)], check=True)
        subprocess.run(["cc", "-nostartfiles", "-no-pie", "-march=x86-64", "-mno-avx",
                        "-O2", "-Wall", "-Wextra", "-Werror",
                        str(HERE / "pty-probe-start.S"),
                        str(HERE / "startup-perf.c"), "-o", str(perf)], check=True)
        subprocess.run(["cc", "-nostdlib", "-static", "-no-pie", "-O2",
                        "-ffreestanding", "-fno-stack-protector", "-fcf-protection=none",
                        "-Wall", "-Wextra", "-Werror", str(HERE / "x11-rtt.c"),
                         "-o", str(rtt)], check=True)
        if args.pty_probe:
            sigintprobe = fixture_path(root, "usr/local/bin/axon-pty-sigint-probe")
            subprocess.run(["cc", "-nostartfiles", "-no-pie", "-march=x86-64", "-mno-avx",
                            "-O2", "-Wall", "-Wextra", "-Werror",
                            str(HERE / "pty-probe-start.S"),
                            str(HERE / "pty-sigint-probe.c"), "-o", str(sigintprobe)],
                           check=True)
            sigprobe = fixture_path(root, "usr/local/bin/axon-sigaltstack-probe")
            subprocess.run(["cc", "-nostartfiles", "-no-pie", "-march=x86-64", "-mno-avx",
                            "-O2", "-Wall", "-Wextra", "-Werror",
                            str(HERE / "pty-probe-start.S"),
                            str(HERE / "sigaltstack-probe.c"), "-o", str(sigprobe)],
                           check=True)
            probe = fixture_path(root, "usr/local/bin/axon-pty-probe")
            # Use guest glibc and a baseline entry, not host-specific CRT
            # objects which can impose x86-64-v3 even with -march=x86-64.
            subprocess.run(["cc", "-nostartfiles", "-no-pie", "-march=x86-64", "-mno-avx",
                            "-O2", "-Wall", "-Wextra", "-Werror",
                            str(HERE / "pty-probe-start.S"),
                            str(ROOT / "tools/pty-linux-probe.c"), "-o", str(probe)],
                           check=True)
        fixture_path(root, "etc/systemd/system/axon-classic-x11-lab.service").write_text("""[Unit]
Description=Disposable classic X11 performance lab
After=systemd-networkd.service network.target
Conflicts=getty@tty1.service
[Service]
Type=simple
ExecStart=/usr/local/sbin/axon-classic-x11-lab
StandardOutput=tty
StandardError=tty
TTYPath=/dev/console
Restart=no
[Install]
WantedBy=multi-user.target
""")
        wants = fixture_path(root, "etc/systemd/system/multi-user.target.wants")
        wants.mkdir(parents=True, exist_ok=True)
        fixture_path(root, "etc/systemd/system/multi-user.target.wants/axon-classic-x11-lab.service").symlink_to(
            "../axon-classic-x11-lab.service")
        owners = lab.ownership_overrides(root, args.sfs.resolve(), work / "owners.pseudo")
        boot = work / "iso/boot"
        (boot / "grub").mkdir(parents=True)
        lab.squashfs_create(root, boot / "initfs.sfs", owners)
        shutil.copyfile(args.kernel, boot / "axon")
        (boot / "grub/grub.cfg").write_text(
            'set timeout=0\nmenuentry "Disposable classic X11 lab" {\n'
            ' linux /boot/axon axon.init=systemd'
            + (' dns.tcp_native=1' if resolver else '') +
            (' xterm.pty_trace=1' if args.trace_xterm_pty else '') +
            '\n initrd /boot/initfs.sfs\n}\n')
        iso = work / "test.iso"
        subprocess.run(["grub-mkrescue", "-o", str(iso), str(work / "iso")],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if args.export_iso:
            with args.export_iso.open("xb") as dest, iso.open("rb") as src:
                shutil.copyfileobj(src, dest)
            print(f"Disposable lab ISO: {args.export_iso}", flush=True)
            return 0
        net = "user,id=n0"
        env = os.environ.copy()
        if resolver:
            # Only the disposable guest uses this TCP DNS relay; X11 TCP stays disabled.
            env["AXON_LAB_DNS_UPSTREAM"] = resolver
            cmd = shlex.quote(sys.executable) + " " + shlex.quote(str(HERE / "dns-forward.py"))
            if "," in cmd:
                raise RuntimeError("QEMU guestfwd does not accept commas in the helper path")
            net += ",guestfwd=tcp:10.0.2.100:53-cmd:" + cmd
            print(f"Guest DNS: TCP relay via {resolver}:53", flush=True)
        else:
            print("Guest DNS: DHCP-provided resolver", flush=True)
        log_path = args.log or Path("/tmp/opencode") / f"axon-classic-x11-{time.time_ns()}.log"
        with log_path.open("xb") as log:
            print(f"Serial log: {log_path}", flush=True)
            machine = f"{args.machine},accel=tcg"
            if args.max_ram_below_4g is not None:
                machine += f",max-ram-below-4g={args.max_ram_below_4g}M"
            command = ["qemu-system-x86_64", "-name", "AxonOS classic X11 lab (temporary)",
                       "-machine", machine, "-m", str(args.memory), "-smp", "1",
                       "-vga", "vmware", "-netdev", net, "-device", "e1000,netdev=n0",
                       "-cdrom", str(iso), "-boot", "d",
                       "-display", env.get("AXON_QEMU_DISPLAY", "gtk"),
                       "-monitor", "none", "-serial", "stdio", "-no-reboot"]
            proc = subprocess.Popen(command, stdin=subprocess.DEVNULL,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
            data = bytearray()
            deadline = time.monotonic() + args.timeout
            result = None
            try:
                with selectors.DefaultSelector() as sel:
                    sel.register(proc.stdout, selectors.EVENT_READ)
                    while time.monotonic() < deadline:
                        if not sel.select(deadline - time.monotonic()):
                            break
                        chunk = os.read(proc.stdout.fileno(), 65536)
                        if not chunk:
                            break
                        log.write(chunk); log.flush()
                        data.extend(chunk)
                        sys.stdout.buffer.write(chunk); sys.stdout.buffer.flush()
                        if b"X11_LAB FAIL " in data:
                            result = False
                            break
                        if args.glx_test and b"GLX_LAB DONE " in data:
                            result = b"GLX_LAB DONE PASS\n" in data
                            break
                        if b"X11_LAB PASS\n" in data and result is None:
                            result = True
                            print("\nTest passed; close the VM window when finished.", flush=True)
                            if args.exit_on_result:
                                break
            finally:
                if proc.poll() is None:
                    proc.terminate()
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill(); proc.wait()
                proc.stdout.close()
        if result is not True:
            print(f"X11 lab did not complete successfully; inspect {log_path}", file=sys.stderr)
            return 1
        return 0


if __name__ == "__main__":
    raise SystemExit(run())
