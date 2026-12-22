# Classic X11 performance lab

This lab downloads `twm`, Xorg, `xterm` and the classic X11 utilities **inside
a newly created, diskless QEMU guest**. It does not install XFCE, write to the
host package database, attach a host disk, or modify an existing VM. The
extracted root and test ISO are temporary; downloaded guest packages disappear
when the VM exits. The source LiveCD remains unchanged.

The supplied SquashFS must be the Debian console LiveCD with systemd,
networkd, udev and APT. The host needs `unsquashfs`, `mksquashfs`,
`grub-mkrescue`, a C compiler, QEMU with GTK, and a visible graphical display.
The host also needs enough RAM for the guest and its downloaded packages.

```sh
python3 tools/classic-x11-lab/run.py \
  --kernel /path/to/axon \
  --sfs /path/to/axonos.sfs \
  --memory 4096 \
  --log /tmp/opencode/classic-x11.log
```

By default the VM stays open after metrics are collected; close its window to
finish. `--exit-on-result` instead exits after a successful benchmark. The
runner uses one vCPU, TCG and `-vga vmware`; results should not be equated to
native hardware or VMware. A timeout or `X11_LAB FAIL` is a failure, not a
successful graphical session.

The guest checks DNS, refreshes APT indexes and installs `twm`, Xorg fbdev,
`xterm`, `xclock`, `xlogo`, `xbiff`, `xman` and `xload`. A classic `twm`
configuration and X11 programs approximate the reference desktop. X11 TCP
listening is disabled; `-ac` is used **only in this disposable guest** to let
the measurement client connect.

The test configuration loads Xorg GLX and requests Mesa software rendering
(`LIBGL_ALWAYS_SOFTWARE=1`). The prebuilt desktop builder includes `mesa-utils`
and Mesa's software drivers, so guest package downloads are unnecessary when
using that image. GLX, OpenGL version and rendering performance remain subject
to guest-side verification; this does not enable VMware GPU acceleration.

If the host resolver requires TCP (`options use-vc`), the runner selects a
reachable host resolver and creates a QEMU TCP DNS relay for this guest only.
Use `--dns-tcp IP` to select an IPv4 resolver explicitly. Without this option,
normal DHCP DNS is used when the host does not request TCP. The relay does not
change the host's resolver; guest DNS, HTTPS and APT must still actually work.
With the relay, the lab passes `dns.tcp_native=1` to its disposable guest.
Older kernels without this experimental option may redirect TCP DNS to UDP
and fail the test.

`--machine pc --max-ram-below-4g 3072` selects an experimental QEMU memory
layout for diagnosing the kernel's low-memory constraints. The limit alone
does not guarantee that much low RAM: for example, QEMU q35 can still place
only 2 GiB below 4 GiB. This option is not a kernel fix.
The guest permits up to 7200 seconds for package installation; use a larger
host `--timeout` (for example 14400) for slow TCG runs. A failed install emits
`APT_INSTALL_RC`; exit code 124 indicates the guest timeout.
Downloads are retried up to three times before installation; installation itself
uses the downloaded archives and is not retried automatically.
Installation uses `--reinstall` because a minimal LiveCD can have packages
listed in dpkg while their desktop data (notably `xkb-data`) was stripped.
The guest checks that the XKB rules exist before starting Xorg.
For a short PTY diagnostic under systemd without installing X11, add
`--pty-probe --exit-on-result`. This exercises the guest's glibc PTY path,
not the complete xterm or desktop session.
`--trace-xterm-pty` opts a supporting kernel into bounded logging of xterm
opens under `/dev/` for diagnostics; it is off by default.

Serial output and the log contain:

* `INSTALL_MS`: guest monotonic time for APT update and package installation.
* `X_READY_MS`: time from launching `xinit` until the X server responds.
* `SESSION_FIRST_TERMINAL_MS`: time until the session's terminal is viewable.
* `RTT_US`: mean, p50, p95 and maximum for 100 X11 `GetInputFocus` round trips
  on one connection. This is X-server protocol latency, **not input-to-photon**.
* `XTERM_MAPPED_MS`: three process-launch-to-viewable-window measurements,
  including polling and client startup overhead.

These are diagnostic measurements, not a guarantee of persistence, a
successful disk installation, or representative application performance on
another VM. A fresh boot starts a fresh measurement; the runner never changes
the ext2 `MAP_SHARED` guard.
