#!/bin/sh
# Replace the installed AxonOS kernel using the image on the live ISO.
set -eu

usage() {
    echo "usage: $0 ROOT_PARTITION" >&2
    echo "example: $0 /dev/sda1 (BIOS) or $0 /dev/sda2 (UEFI)" >&2
    exit 2
}

[ "$#" -eq 1 ] || usage
ROOT_PART=$1
case "$ROOT_PART" in
    /dev/*) ;;
    *) usage ;;
esac

if [ "$(id -u)" -ne 0 ]; then
    echo "axon-update-kernel: run as root" >&2
    exit 1
fi
[ -b "$ROOT_PART" ] || {
    echo "axon-update-kernel: not a block device: $ROOT_PART" >&2
    exit 1
}
command -v lsblk >/dev/null 2>&1 || {
    echo "axon-update-kernel: missing tool: lsblk" >&2
    exit 1
}
[ "$(lsblk -dnro TYPE "$ROOT_PART")" = part ] || {
    echo "axon-update-kernel: specify the root partition, not the whole disk" >&2
    exit 1
}
[ "$(lsblk -dnro FSTYPE "$ROOT_PART")" = ext2 ] || {
    echo "axon-update-kernel: root partition must be ext2: $ROOT_PART" >&2
    exit 1
}
MOUNTED_AT=$(lsblk -dnro MOUNTPOINT "$ROOT_PART")
[ -z "$MOUNTED_AT" ] || {
    echo "axon-update-kernel: root partition is already mounted at $MOUNTED_AT" >&2
    exit 1
}

for tool in mount umount mountpoint cp mv sync date grep rm; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "axon-update-kernel: missing tool: $tool" >&2
        exit 1
    }
done

MEDIA=/mnt/axon-kernel-media
TARGET=/mnt/axon-kernel-target
[ ! -L "$MEDIA" ] || {
    echo "axon-update-kernel: refusing symlink media path: $MEDIA" >&2
    exit 1
}
[ ! -L "$TARGET" ] || {
    echo "axon-update-kernel: refusing symlink target path: $TARGET" >&2
    exit 1
}
mkdir -p "$MEDIA" "$TARGET"
mountpoint -q "$MEDIA" && {
    echo "axon-update-kernel: media mount path is already in use: $MEDIA" >&2
    exit 1
}
mountpoint -q "$TARGET" && {
    echo "axon-update-kernel: target mount path is already in use: $TARGET" >&2
    exit 1
}

MEDIA_MOUNTED=0
TARGET_MOUNTED=0
TEMP=
cleanup() {
    if [ -n "$TEMP" ]; then
        rm -f "$TEMP"
    fi
    if [ "$TARGET_MOUNTED" -eq 1 ]; then
        umount "$TARGET" || echo "axon-update-kernel: warning: could not unmount $TARGET" >&2
    fi
    if [ "$MEDIA_MOUNTED" -eq 1 ]; then
        umount "$MEDIA" || echo "axon-update-kernel: warning: could not unmount $MEDIA" >&2
    fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

mount -t iso9660 /dev/sr0 "$MEDIA" 2>/dev/null || \
    mount -t iso9660 /dev/sr1 "$MEDIA" || {
        echo "axon-update-kernel: cannot mount the live AxonOS CD" >&2
        exit 1
    }
MEDIA_MOUNTED=1
[ -s "$MEDIA/boot/axon" ] || {
    echo "axon-update-kernel: live CD has no kernel at /boot/axon" >&2
    exit 1
}

mount -t ext2 "$ROOT_PART" "$TARGET" || {
    echo "axon-update-kernel: cannot mount root partition $ROOT_PART" >&2
    exit 1
}
TARGET_MOUNTED=1
[ -d "$TARGET/boot" ] && [ -f "$TARGET/boot/axon" ] || {
    echo "axon-update-kernel: installed /boot/axon not found on $ROOT_PART" >&2
    exit 1
}
[ ! -L "$TARGET/boot/axon" ] || {
    echo "axon-update-kernel: refusing symlink kernel in installed /boot" >&2
    exit 1
}
grep -Eq '^[[:space:]]*linux[[:space:]]+/boot/axon([[:space:]]|$)' \
    "$TARGET/boot/grub/grub.cfg" || {
        echo "axon-update-kernel: GRUB does not load /boot/axon; refusing update" >&2
        exit 1
    }

STAMP=$(date +%Y%m%d-%H%M%S)
BACKUP="$TARGET/boot/axon.backup.$STAMP"
TEMP="$TARGET/boot/.axon.new.$$"
[ ! -e "$BACKUP" ] && [ ! -e "$TEMP" ] || {
    echo "axon-update-kernel: backup or temporary path already exists" >&2
    exit 1
}

echo "Backing up installed kernel to /boot/axon.backup.$STAMP"
cp -p "$TARGET/boot/axon" "$BACKUP"
echo "Copying live CD kernel to /boot/axon"
cp -p "$MEDIA/boot/axon" "$TEMP"
sync
mv -f "$TEMP" "$TARGET/boot/axon"
sync

echo "Kernel updated from the live CD."
echo "Previous kernel: /boot/axon.backup.$STAMP"
