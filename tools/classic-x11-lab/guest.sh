#!/bin/sh
# This modifies only the disposable live VM created by run.py.
set -eu
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root USER=root LC_ALL=C DEBIAN_FRONTEND=noninteractive
export LIBGL_ALWAYS_SOFTWARE=1
exec </dev/console >/dev/console 2>&1
[ -f /etc/axon-classic-x11-lab ] || {
    echo "X11_LAB FAIL missing_disposable_marker"; exit 1;
}
ms() { awk '{printf "%.0f\n", $1 * 1000}' /proc/uptime; }
fail() { echo "X11_LAB FAIL $1"; exit 1; }
echo "X11_LAB START disposable_live_vm"
if [ -f /etc/axon-classic-prebuilt ]; then
    echo "X11_LAB PREBUILT_DESKTOP"
    if [ ! -f /etc/axon-classic-glx-test ]; then
    GLIBC_TUNABLES=glibc.cpu.hwcaps=-AVX,-AVX2,-AVX512F,-FMA \
        timeout 30 /usr/local/bin/axon-null-probe > /tmp/axon-null-probe.log 2>&1 ||
        echo "NULL_PROBE INCOMPLETE_OR_FAILED" >> /tmp/axon-null-probe.log
    cat /tmp/axon-null-probe.log
    GLIBC_TUNABLES=glibc.cpu.hwcaps=-AVX,-AVX2,-AVX512F,-FMA \
        timeout 30 /usr/local/bin/axon-userns-probe > /tmp/axon-userns-probe.log 2>&1 ||
        echo "USERNS_PROBE INCOMPLETE_OR_FAILED" >> /tmp/axon-userns-probe.log
    cat /tmp/axon-userns-probe.log
    GLIBC_TUNABLES=glibc.cpu.hwcaps=-AVX,-AVX2,-AVX512F,-FMA \
        timeout 90 /usr/local/bin/axon-startup-perf > /tmp/axon-startup-perf.log 2>&1 ||
        echo "X11_LAB PERF_BASELINE_INCOMPLETE"
    cat /tmp/axon-startup-perf.log
    fi
else
if [ -f /etc/axon-classic-x11-dns-tcp ]; then
    # QEMU guestfwd sends DNS-over-TCP to the host's configured resolver.
    rm -f /etc/resolv.conf
    printf 'nameserver 10.0.2.100\noptions use-vc timeout:3 attempts:2\n' > /etc/resolv.conf
fi
i=0
while ! timeout 15 getent ahostsv4 deb.debian.org >/dev/null 2>&1; do
    i=$((i + 1))
    [ "$i" -lt 6 ] || fail dns
    sleep 5
done
echo "X11_LAB DNS_OK"
begin=$(ms)
timeout 900 apt-get -o APT::Sandbox::User=root -o APT::Sandbox::Seccomp=false \
    -o APT::Update::Error-Mode=any update || fail apt_update
apt_desktop() {
    timeout 7200 apt-get -o APT::Sandbox::User=root -o APT::Sandbox::Seccomp=false \
        -o Acquire::Retries=3 -y --reinstall --no-install-recommends "$@" install \
        xserver-xorg-core xserver-xorg-video-fbdev \
        xserver-xorg-input-evdev xinit twm xterm x11-apps x11-utils \
        x11-xserver-utils xfonts-base xkb-data x11-xkb-utils xauth \
        mesa-utils libgl1-mesa-dri libglx-mesa0
}
attempt=1
while ! apt_desktop --download-only; do
    echo "X11_LAB DOWNLOAD_FAILED attempt=$attempt"
    [ "$attempt" -lt 3 ] || fail apt_download
    attempt=$((attempt + 1))
    sleep 5
done
apt_desktop --no-download || {
    rc=$?
    echo "X11_LAB APT_INSTALL_RC=$rc"
    fail apt_install
}
end=$(ms)
echo "X11_LAB INSTALL_MS=$((end - begin))"
fi
[ -r /usr/share/X11/xkb/rules/base ] || fail missing_xkb_rules
for app in Xorg xinit twm xterm xclock xlogo xbiff xman xload xset xwininfo; do
    command -v "$app" >/dev/null 2>&1 || fail "missing_$app"
done
mkdir -p /tmp/.X11-unix /tmp/.ICE-unix /run/user/0
chmod 1777 /tmp/.X11-unix /tmp/.ICE-unix
chmod 700 /run/user/0
export DISPLAY=:0
echo "X11_LAB XKB_PREFLIGHT"
command -v xkbcomp || true
xkbcomp -version || true
ls -ld /usr/share/X11/xkb /usr/share/X11/xkb/compiled /var/lib/xkb /tmp || true
begin=$(ms)
# -ac is limited to this diskless test VM; X11 TCP is disabled.
/usr/bin/xinit /usr/local/bin/axon-classic-session -- /usr/lib/xorg/Xorg :0 vt1 \
    -config /etc/X11/axon-classic-lab.conf -nolisten tcp -noreset -ac \
    -verbose 7 -logverbose 7 &
xpid=$!
if [ -f /etc/axon-classic-prebuilt ]; then
    # Sparse samples only: correlate xload's graph with kernel counters
    # without continuously starting monitoring programs in the guest.
    (
        for sample in 1 2 3 4; do
            sleep 30
            echo "X11_LAB LOAD_SAMPLE=$sample uptime_ms=$(ms)"
            cat /proc/loadavg
            /usr/bin/busybox head -n 2 /proc/stat
        done
    ) &
fi
i=0
until timeout 30 xset q >/dev/null 2>&1; do
    if ! kill -0 "$xpid" 2>/dev/null; then
        echo "X11_LAB XORG_LOG_BEGIN"
        cat /var/log/Xorg.0.log || true
        echo "X11_LAB XORG_LOG_END"
        fail xorg_exited
    fi
    i=$((i + 1)); [ "$i" -lt 300 ] || fail xorg_timeout
    sleep 1
done
end=$(ms)
echo "X11_LAB X_READY_MS=$((end - begin))"
if [ -f /etc/axon-classic-glx-test ]; then
    # The GLX test runs in the session; do not start measurement pollers.
    wait "$xpid" || fail session_exited
    exit 0
fi
i=0
until /usr/bin/busybox pidof twm >/dev/null 2>&1 &&
      timeout 3 xwininfo -name AXON_CLASSIC_TERM 2>/dev/null | grep -q 'Map State: IsViewable'; do
    kill -0 "$xpid" 2>/dev/null || fail session_exited
    i=$((i + 1)); [ "$i" -lt 300 ] || fail terminal_timeout
    sleep 1
done
end=$(ms)
echo "X11_LAB SESSION_FIRST_TERMINAL_MS=$((end - begin))"
measure_session() {
    timeout 90 /usr/local/bin/axon-x11-rtt || return 1
    i=1
    while [ "$i" -le 3 ]; do
        title="AXON_LAB_LAUNCH_$i"
        begin=$(ms)
        xterm -title "$title" -e /bin/sh -c 'sleep 300' &
        client=$!
        attempt=0
        until timeout 3 xwininfo -name "$title" 2>/dev/null | grep -q 'Map State: IsViewable'; do
            if ! kill -0 "$client" 2>/dev/null; then
                wait "$client" 2>/dev/null || true
                echo "X11_LAB METRIC_FAIL app_exited"
                return 1
            fi
            attempt=$((attempt + 1))
            if [ "$attempt" -ge 120 ]; then
                kill "$client" 2>/dev/null || true
                wait "$client" 2>/dev/null || true
                echo "X11_LAB METRIC_FAIL app_timeout"
                return 1
            fi
            sleep 0.1
        done
        end=$(ms)
        echo "X11_LAB XTERM_MAPPED_MS sample=$i value=$((end - begin))"
        kill "$client" 2>/dev/null || true
        wait "$client" 2>/dev/null || true
        i=$((i + 1))
    done
}
if measure_session; then
    echo "X11_LAB PASS"
else
    echo "X11_LAB METRIC_FAIL incomplete_session_measurements"
fi
# A failed benchmark must not end this service and have systemd kill xinit.
wait "$xpid" || fail session_exited
