#!/bin/sh
# Diagnostic runs only in the disposable guest created by run.py.
set -eu
export PATH=/usr/sbin:/usr/bin:/sbin:/bin LC_ALL=C
exec </dev/console >/dev/console 2>&1
[ -f /etc/axon-classic-x11-lab ] || { echo "X11_LAB FAIL missing_disposable_marker"; exit 1; }
echo "X11_LAB PTY_PROBE_START"
GLIBC_TUNABLES=glibc.cpu.hwcaps=-AVX,-AVX2,-AVX512F,-FMA \
    timeout 45 /usr/local/bin/axon-pty-sigint-probe || {
    echo "X11_LAB FAIL pty_sigint_probe"
    exit 1
}
GLIBC_TUNABLES=glibc.cpu.hwcaps=-AVX,-AVX2,-AVX512F,-FMA \
    timeout 45 /usr/local/bin/axon-sigaltstack-probe || {
    echo "X11_LAB FAIL sigaltstack_probe"
    exit 1
}
ls -ld /dev/ptmx /dev/pts /dev/pts/ptmx || true
GLIBC_TUNABLES=glibc.cpu.hwcaps=-AVX,-AVX2,-AVX512F,-FMA \
    timeout 45 /usr/local/bin/axon-pty-probe > /tmp/axon-pty-probe.log 2>&1 || {
    cat /tmp/axon-pty-probe.log
    echo "X11_LAB FAIL pty_probe"
    exit 1
}
cat /tmp/axon-pty-probe.log
for operation in 'posix_openpt: rc=' 'TIOCGPTN: rc=0' 'grantpt: rc=0' \
    'unlockpt: rc=0' 'stat slave: rc=0' 'open slave: rc=' 'TCGETS slave: rc=0' \
    'xterm fork: PASS' 'exec no ctty: PASS' 'exec keeps ctty: PASS'; do
    grep -F "$operation" /tmp/axon-pty-probe.log >/dev/null || {
        echo "X11_LAB FAIL pty_operation"
        exit 1
    }
done
if ! grep -E 'posix_openpt: rc=[0-9]+' /tmp/axon-pty-probe.log >/dev/null ||
   ! grep -E 'open slave: rc=[0-9]+' /tmp/axon-pty-probe.log >/dev/null; then
    echo "X11_LAB FAIL pty_descriptor"
    exit 1
fi
echo "X11_LAB PASS"
