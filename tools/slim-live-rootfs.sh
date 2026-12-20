#!/usr/bin/env bash
set -euo pipefail

root="${1:?usage: slim-live-rootfs.sh ROOTFS}"
[[ -f "$root/etc/debian_version" && -f "$root/var/lib/dpkg/status" ]] || {
    echo "slim-live-rootfs: not a Debian rootfs: $root" >&2
    exit 1
}

mapfile -t packages < <(python3 - "$root/var/lib/dpkg/status" <<'PY'
from pathlib import Path
import re
import sys

# grub-common depends on libfreetype6 even in a console-only installation.
# Purging it removes GRUB and the base-package pass immediately reinstalls both.
remove = re.compile(
    r"^(?:"
    r"task-(?:desktop|gnome|kde|xfce|cinnamon|mate|lxde|lxqt).*|"
    r"xfce4(?:-|$).*|xfwm4|xfdesktop4|xfce4-panel|xfce4-session|"
    r"xfce4-settings|xfconf|libxfce.*|thunar(?:-|$)|"
    r"xorg(?:-|$).*|xserver-xorg(?:-|$).*|x11-.*|xfonts.*|fonts-.*|"
    r"xinit|xauth|xterm|xserver-common|"
    r"openbox|tint2|pcmanfm|dbus-x11|at-spi2-core|pm-utils|"
    r"gdm3|lightdm|sddm|"
    r"libx11.*|libxext.*|libxrender.*|libxrandr.*|libxinerama.*|"
    r"libxfixes.*|libxcursor.*|libxdamage.*|libxcomposite.*|"
    r"libxkbcommon.*|libxcb-.*|libwayland-.*|"
    r"libgtk-.*|libatk.*|libpango.*|libcairo.*|"
    r"libfontconfig.*|"
    r".*-icon-theme"
    r")$")

for paragraph in Path(sys.argv[1]).read_text(errors="replace").split("\n\n"):
    fields = {}
    for line in paragraph.splitlines():
        if line and not line[0].isspace() and ": " in line:
            key, value = line.split(": ", 1)
            fields[key] = value
    if fields.get("Status") != "install ok installed":
        continue
    package = fields.get("Package", "")
    if remove.match(package):
        print(package)
PY
)

base_packages=(
    ca-certificates systemd systemd-sysv systemd-resolved udev e2fsprogs locales
    console-setup-linux dbus net-tools util-linux dialog perl
    libterm-readline-perl-perl grub-common grub-pc grub-efi-amd64-bin
    fdisk dosfstools mtools wget
)

policy="$root/usr/sbin/policy-rc.d"
had_policy=0
if [[ -e "$policy" || -L "$policy" ]]; then
    cp -a "$policy" "$policy.axon-slim-backup"
    had_policy=1
fi
cleanup() {
    rm -f "$policy"
    if [[ "$had_policy" == 1 ]]; then
        mv "$policy.axon-slim-backup" "$policy"
    fi
}
trap cleanup EXIT
printf '#!/bin/sh\nexit 101\n' > "$policy"
chmod 0755 "$policy"

if ((${#packages[@]})); then
    printf 'slim-live-rootfs: purging %d graphical packages\n' "${#packages[@]}"
    DEBIAN_FRONTEND=noninteractive LC_ALL=C unshare -Ur chroot "$root" /usr/bin/apt-get \
        -o APT::Sandbox::User=root -o APT::Sandbox::Seccomp=false \
        -y purge "${packages[@]}"
fi
DEBIAN_FRONTEND=noninteractive LC_ALL=C unshare -Ur chroot "$root" /usr/bin/apt-get \
    -o APT::Sandbox::User=root -o APT::Sandbox::Seccomp=false \
    -y --no-install-recommends install "${base_packages[@]}"
DEBIAN_FRONTEND=noninteractive LC_ALL=C unshare -Ur chroot "$root" /usr/bin/apt-get \
    -o APT::Sandbox::User=root -o APT::Sandbox::Seccomp=false \
    -y --purge autoremove
DEBIAN_FRONTEND=noninteractive LC_ALL=C unshare -Ur chroot "$root" /usr/bin/apt-get clean

rm -rf "$root/etc/X11" "$root/etc/xdg/xfce4" "$root/usr/share/X11" "$root/usr/share/xfce4" \
    "$root/usr/share/xsessions" "$root/usr/share/wayland-sessions" \
    "$root/usr/lib/xorg" "$root/usr/lib/xfce4" "$root/root/.xinitrc"
rm -f "$root/usr/local/bin/ax-xfce-check"
rm -f "$root/usr/share/doc/keyboard-configuration/xorg.lst"
if [[ -d "$root/usr/share/fonts" ]]; then
    find "$root/usr/share/fonts" -mindepth 1 -maxdepth 1 \
        ! -name console.psf -exec rm -rf -- {} +
fi

for required in \
    /usr/bin/apt-get /usr/bin/dpkg /usr/bin/dialog \
    /usr/lib/systemd/systemd /usr/lib/systemd/systemd-udevd \
    /usr/lib/systemd/system/systemd-udev-trigger.service /usr/sbin/grub-install \
    /usr/sbin/mke2fs /usr/sbin/fdisk /usr/sbin/sfdisk \
    /usr/sbin/mkfs.vfat /usr/sbin/locale-gen \
    /usr/share/i18n/SUPPORTED /usr/share/fonts/console.psf; do
    [[ -e "$root$required" ]] || {
        echo "slim-live-rootfs: required base component missing: $required" >&2
        exit 1
    }
done

if find "$root/etc" "$root/usr" \( -path "$root/usr/share/consolefonts" -prune \) -o \
    \( -iname '*xfce*' -o -iname '*xorg*' -o -path "$root/usr/lib/xorg/*" -o \
       -path "$root/usr/share/X11/*" -o -path "$root/usr/share/fonts/X11/*" \) \
    -print -quit | grep . >/dev/null; then
    echo "slim-live-rootfs: graphical files remain in /usr" >&2
    exit 1
fi
echo "slim-live-rootfs: console-only Debian rootfs ready"
