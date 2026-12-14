#!/usr/bin/env bash
# Build first-login caches using the image's own libraries and absolute paths.
set -euo pipefail
root="${1:?usage: bash tools/prepare-xfce-caches.sh ROOTFS}"
[[ -f "$root/etc/debian_version" ]] || { echo "not a Debian root: $root" >&2; exit 1; }
# System-only: never scan or modify cached user homes.
unshare -Ur chroot "$root" /usr/bin/fc-cache --system-only
unshare -Ur chroot "$root" /bin/sh -eu -c '
    for theme in /usr/share/icons/*; do
        [ -d "$theme" ] && [ -f "$theme/index.theme" ] || continue
        /usr/bin/gtk-update-icon-cache --quiet "$theme"
    done
'
