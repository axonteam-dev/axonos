#!/bin/sh
# Classic X11 session in the disposable benchmark VM.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root USER=root XDG_SESSION_TYPE=x11 DISPLAY="${DISPLAY:-:0}"
export XDG_RUNTIME_DIR=/run/user/0
mkdir -p "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
if [ -x /usr/bin/xrdb ] && [ -r "$HOME/.Xdefaults" ]; then
    /usr/bin/xrdb -merge "$HOME/.Xdefaults" || true
fi
/usr/bin/xsetroot -solid '#526a70' &
# The minimal X11 font set may not contain fonts for every system locale.
# Keep twm's core-font matching in the C locale without changing applications.
LC_ALL=C /usr/bin/twm &
wm=$!
/usr/bin/xterm -title AXON_CLASSIC_TERM -geometry 80x24+15+390 &
/usr/bin/xclock -analog -geometry 120x120+525+25 &
/usr/bin/xlogo -geometry 230x230+655+25 &
/usr/bin/xbiff -geometry 64x64+130+25 &
/usr/bin/xman -geometry 145x80+235+25 &
/usr/bin/xload -geometry 120x100+775+265 &
if [ -f /etc/axon-classic-glx-test ]; then
    (
        echo "GLX_LAB START" >/dev/console
        echo "LOAD_SAMPLE BASELINE_BEGIN" >/dev/console
        timeout 90 /usr/local/bin/axon-load-sample >/dev/console 2>&1 ||
            echo "LOAD_SAMPLE BASELINE_INCOMPLETE" >/dev/console
        echo "LOAD_SAMPLE BASELINE_END" >/dev/console
        timeout 180 glxinfo -B >/tmp/axon-glxinfo.log 2>&1
        info_rc=$?
        cat /tmp/axon-glxinfo.log >/dev/console
        echo "GLX_LAB GLXINFO_EXIT=$info_rc" >/dev/console
        timeout 180 stdbuf -oL glxgears -info >/tmp/axon-glxgears.log 2>&1 &
        gears=$!
        echo "LOAD_SAMPLE GLX_BEGIN" >/dev/console
        timeout 90 /usr/local/bin/axon-load-sample >/dev/console 2>&1 ||
            echo "LOAD_SAMPLE GLX_INCOMPLETE" >/dev/console
        echo "LOAD_SAMPLE GLX_END" >/dev/console
        wait "$gears"
        rc=$?
        cat /tmp/axon-glxgears.log >/dev/console
        if [ "$info_rc" -eq 0 ] && [ "$rc" -eq 124 ] &&
           grep -q 'frames in' /tmp/axon-glxgears.log; then
            echo "GLX_LAB DONE PASS" >/dev/console
        else
            echo "GLX_LAB DONE FAIL glxinfo=$info_rc glxgears=$rc" >/dev/console
        fi
    ) &
elif [ -f /etc/axon-classic-prebuilt ]; then
    (
        echo "X11_LAB FIREFOX_START" >/dev/console
        /usr/lib/firefox-esr/firefox-esr --no-remote about:blank >/tmp/axon-firefox.log 2>&1
        rc=$?
        echo "X11_LAB FIREFOX_EXIT=$rc" >/dev/console
        /usr/bin/busybox tail -n 25 /tmp/axon-firefox.log >/dev/console
        dmesg > /tmp/axon-firefox-kernel.log
        /usr/bin/busybox grep -Ei 'firefox|crashhelper|user-pf|user-sigill|filemap-fault|ENOMEM|segfault|invalid opcode' \
            /tmp/axon-firefox-kernel.log > /tmp/axon-firefox-filtered.log || true
        echo "X11_LAB FIREFOX_KERNEL_FILTERED_BEGIN" >/dev/console
        /usr/bin/busybox tail -n 100 /tmp/axon-firefox-filtered.log >/dev/console
        echo "X11_LAB FIREFOX_KERNEL_FILTERED_END" >/dev/console
    ) &
fi
wait "$wm"
