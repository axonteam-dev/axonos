#!/usr/bin/env bash
# Repack a persistent root directory, initially extracted from the current SFS.
set -euo pipefail
[[ $# == 2 ]] || { echo "usage: build-initrd.sh ARCHIVE ROOT" >&2; exit 2; }
archive="$(realpath -m "$1")"
root="$(realpath -m "$2")"
[[ -f "$archive" ]] || { echo "build-initrd: missing $archive" >&2; exit 1; }
[[ "$root" != "/" && "$archive" != "$root"/* ]] || {
    echo "build-initrd: invalid root directory" >&2; exit 1;
}
command -v unshare >/dev/null
command -v unsquashfs >/dev/null
command -v mksquashfs >/dev/null
mkdir -p "$(dirname "$root")"
stage=""
packed=""
cleanup() {
    [[ -z "$stage" ]] || unshare --user --map-root-user --map-auto rm -rf -- "$stage"
    [[ -z "$packed" ]] || rm -f -- "$packed"
}
trap cleanup EXIT
if [[ ! -e "$root" ]]; then
    stage="$(mktemp -d "$(dirname "$root")/.initrd-root.XXXXXX")"
    unshare --user --map-root-user --map-auto unsquashfs -no-progress -processors 2 \
        -d "$stage/root" "$archive" >/dev/null
    unshare --user --map-root-user --map-auto mv -T -- "$stage/root" "$root"
    rmdir "$stage"
    stage=""
    echo "build-initrd: extracted existing archive to $root"
fi
[[ -d "$root" && ! -L "$root" ]] || {
    echo "build-initrd: not a root directory: $root" >&2; exit 1;
}
packed="$(mktemp "$(dirname "$archive")/.initfs.XXXXXX")"
unshare --user --map-root-user --map-auto mksquashfs "$root" "$packed" \
    -noappend -comp gzip -processors 2 >/dev/null
chmod --reference="$archive" "$packed"
mv -f -- "$packed" "$archive"
packed=""
echo "build-initrd: wrote $archive from $root"
