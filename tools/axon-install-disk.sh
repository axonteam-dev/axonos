#!/bin/sh
# Destructive installer: replace one whole disk with a persistent AxonOS root.
# Run from the live ISO. No disk is touched without --yes-wipe.
set -eu

DISK=
HOSTNAME=
PROXY=
LAYOUT=guided
ROOT_PART=
EFI_PART=
EFI_FORMAT=format
MOUNT_FILE=
MIRROR=https://deb.debian.org/debian
LOCALE=en_US.UTF-8
DESKTOP=none
PACKAGES=
SERVICES=
EXTRA_SERVICES=
CONFIRM=0
EXTRA_MOUNTPOINTS=" "
PRESERVE_MOUNTPOINTS=" "

usage() {
    echo "usage: $0 --disk /dev/sdX --hostname NAME [--layout guided|custom]" >&2
    echo "       [--root-partition DEV] [--efi-partition DEV] [--efi-format format|keep]" >&2
    echo "       [--mount-file FILE] [--mirror URL] [--locale LOCALE] [--desktop NAME]" >&2
    echo "       [--packages LIST] [--services ssh,web] [--enable-services LIST]" >&2
    echo "       [--proxy URL] [--yes-wipe]" >&2
    echo "mount-file rows: PARTITION MOUNTPOINT format|keep" >&2
    exit 2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --disk) [ "$#" -ge 2 ] || usage; DISK=$2; shift 2 ;;
        --hostname) [ "$#" -ge 2 ] || usage; HOSTNAME=$2; shift 2 ;;
        --proxy) [ "$#" -ge 2 ] || usage; PROXY=$2; shift 2 ;;
        --layout) [ "$#" -ge 2 ] || usage; LAYOUT=$2; shift 2 ;;
        --root-partition) [ "$#" -ge 2 ] || usage; ROOT_PART=$2; shift 2 ;;
        --efi-partition) [ "$#" -ge 2 ] || usage; EFI_PART=$2; shift 2 ;;
        --efi-format) [ "$#" -ge 2 ] || usage; EFI_FORMAT=$2; shift 2 ;;
        --mount-file) [ "$#" -ge 2 ] || usage; MOUNT_FILE=$2; shift 2 ;;
        --mirror) [ "$#" -ge 2 ] || usage; MIRROR=$2; shift 2 ;;
        --locale) [ "$#" -ge 2 ] || usage; LOCALE=$2; shift 2 ;;
        --desktop) [ "$#" -ge 2 ] || usage; DESKTOP=$2; shift 2 ;;
        --packages) [ "$#" -ge 2 ] || usage; PACKAGES=$2; shift 2 ;;
        --services) [ "$#" -ge 2 ] || usage; SERVICES=$2; shift 2 ;;
        --enable-services) [ "$#" -ge 2 ] || usage; EXTRA_SERVICES=$2; shift 2 ;;
        --yes-wipe) CONFIRM=1; shift ;;
        -h|--help) usage ;;
        *) echo "unknown option: $1" >&2; usage ;;
    esac
done
set -- $EXTRA_SERVICES
for unit in "$@"; do
    case "$unit" in
        [A-Za-z0-9]*.service) ;;
        *) echo "extra service names must end in .service: $unit" >&2; exit 2 ;;
    esac
    case "$unit" in
        *..*|*/*|*[!A-Za-z0-9@_.-]*)
            echo "invalid systemd service unit: $unit" >&2
            exit 2 ;;
    esac
done

[ -n "$DISK" ] && [ -n "$HOSTNAME" ] || usage
case "$LAYOUT" in guided|custom) ;; *) echo "layout must be guided or custom" >&2; exit 2 ;; esac
case "$EFI_FORMAT" in format|keep) ;; *) echo "EFI format choice must be format or keep" >&2; exit 2 ;; esac
case "$MIRROR" in
    http://?*|https://?*) ;;
    *) echo "mirror must be an http:// or https:// URL" >&2; exit 2 ;;
esac
case "$MIRROR" in *[!A-Za-z0-9._:/+-]*)
    echo "mirror URL contains unsupported characters" >&2
    exit 2 ;;
esac
case "$LOCALE" in
    *[!A-Za-z0-9_.@-]*|'') echo "invalid locale name" >&2; exit 2 ;;
esac
[ -r /usr/share/i18n/SUPPORTED ] &&
    grep -Fx "$LOCALE UTF-8" /usr/share/i18n/SUPPORTED >/dev/null || {
        echo "locale is not supported by the LiveCD locales package: $LOCALE" >&2
        exit 2
    }
case "$DESKTOP" in
    none|gnome|kde|xfce|cinnamon|mate|lxde|lxqt|gnome-flashback) ;;
    *) echo "unsupported desktop selection: $DESKTOP" >&2; exit 2 ;;
esac

case ",$SERVICES," in
    *,,*) [ -z "$SERVICES" ] || { echo "invalid service list" >&2; exit 2; } ;;
esac
old_ifs=$IFS
IFS=,
set -f
set -- $PACKAGES
for package in "$@"; do
    case "$package" in
        ''|[!a-z0-9]*|*[!a-z0-9+.-]*)
            [ -z "$PACKAGES" ] && continue
            echo "invalid package name: $package" >&2
            exit 2 ;;
    esac
done
set -- $SERVICES
for service in "$@"; do
    case "$service" in
        ''|ssh|web) ;;
        *) echo "unsupported service selection: $service" >&2; exit 2 ;;
    esac
done
IFS=$old_ifs
set +f
case "$HOSTNAME" in
    -*|*-|*[!A-Za-z0-9-]*)
        echo "hostname must contain only ASCII letters, digits and internal hyphens" >&2
        exit 2 ;;
esac
[ "${#HOSTNAME}" -le 63 ] || { echo "hostname is longer than 63 characters" >&2; exit 2; }

if [ -n "$PROXY" ]; then
    case "$PROXY" in
        http://?*|https://?*) ;;
        *) echo "proxy must be an http:// or https:// URL" >&2; exit 2 ;;
    esac
    case "$PROXY" in
        *[[:space:]]*|*\"*|*\\*)
            echo "proxy URL must not contain whitespace, quotes or backslashes" >&2
            exit 2 ;;
    esac
fi

if [ "$CONFIRM" -ne 1 ]; then
    printf 'WARNING: this will erase all data on %s. Type the exact disk path to continue: ' "$DISK" >&2
    IFS= read -r answer || {
        echo "no confirmation received; nothing was changed" >&2
        exit 2
    }
    [ "$answer" = "$DISK" ] || {
        echo "confirmation did not match; nothing was changed" >&2
        exit 2
    }
fi

[ -b "$DISK" ] || { echo "not a block device: $DISK" >&2; exit 1; }
command -v lsblk >/dev/null 2>&1 || { echo "missing tool: lsblk" >&2; exit 1; }
[ "$(lsblk -dnro TYPE "$DISK")" = disk ] || {
    echo "target must be a whole disk, not a partition: $DISK" >&2
    exit 1
}

for tool in lsblk sfdisk mkfs.ext2 mount umount cp mkdir chmod grub-install \
            blockdev mountpoint sync sed mkfs.vfat blkid chroot getent timeout; do
    command -v "$tool" >/dev/null 2>&1 || {
        [ "$tool" = mkfs.vfat ] && [ ! -d /sys/firmware/efi ] && continue
        echo "missing tool: $tool" >&2
        exit 1
    }
done

# APT always downloads packages. Check name resolution before touching the
# selected disk; when using a proxy only the proxy host must resolve locally.
# This is a necessary check, not a guarantee of connectivity or working APT.
network_endpoint=${PROXY:-$MIRROR}
network_authority=${network_endpoint#*://}
network_authority=${network_authority%%/*}
network_authority=${network_authority##*@}
case "$network_authority" in
    \[*\]*) network_host=${network_authority%%]*}; network_host=${network_host#\[} ;;
    *) network_host=${network_authority%%:*} ;;
esac
if [ -z "$network_host" ] || ! timeout 15 getent ahostsv4 "$network_host" >/dev/null 2>&1; then
    echo "cannot resolve package mirror or proxy host; no disk changes were made" >&2
    echo "check the live system network and DNS before starting the installer again" >&2
    exit 1
fi

if [ -d /sys/firmware/efi ]; then BOOT_MODE=uefi; else BOOT_MODE=bios; fi
if [ "$LAYOUT" = guided ]; then
    if [ "$BOOT_MODE" = uefi ]; then
        case "$DISK" in
            *[0-9]) EFI_PART=${DISK}p1; ROOT_PART=${DISK}p2 ;;
            *) EFI_PART=${DISK}1; ROOT_PART=${DISK}2 ;;
        esac
    else
        case "$DISK" in
            *[0-9]) ROOT_PART=${DISK}p1 ;;
            *) ROOT_PART=${DISK}1 ;;
        esac
    fi
else
    [ -n "$ROOT_PART" ] || { echo "custom layout requires --root-partition" >&2; exit 2; }
    if [ "$BOOT_MODE" = uefi ] && [ -z "$EFI_PART" ]; then
        echo "custom UEFI layout requires --efi-partition" >&2
        exit 2
    fi
    [ -n "$MOUNT_FILE" ] && [ -f "$MOUNT_FILE" ] && [ ! -L "$MOUNT_FILE" ] || {
        echo "custom layout requires a regular --mount-file" >&2
        exit 2
    }
fi

MNT=/mnt/axon-target
MEDIA=/mnt/axon-install-media
[ ! -L "$MNT" ] || { echo "refusing symlink target: $MNT" >&2; exit 1; }
[ ! -L "$MEDIA" ] || { echo "refusing symlink media path: $MEDIA" >&2; exit 1; }
mkdir -p "$MNT" "$MEDIA"
if mountpoint -q "$MNT"; then
    echo "refusing mounted target: $MNT" >&2
    exit 1
fi
if mountpoint -q "$MEDIA"; then
    echo "refusing mounted media path: $MEDIA" >&2
    exit 1
fi
if [ "$LAYOUT" = guided ]; then
    MOUNTS=$(lsblk -nrpo MOUNTPOINT "$DISK" | sed '/^[[:space:]]*$/d')
    [ -z "$MOUNTS" ] || {
        echo "refusing disk with mounted filesystems:" >&2
        echo "$MOUNTS" >&2
        exit 1
    }
else
    for partition in "$ROOT_PART" ${EFI_PART:+"$EFI_PART"}; do
        case "$partition" in /dev/*) ;; *) echo "invalid partition path: $partition" >&2; exit 2 ;; esac
        [ -b "$partition" ] || { echo "not a block partition: $partition" >&2; exit 1; }
        [ "$(lsblk -dnro TYPE "$partition")" = part ] || {
            echo "not a partition: $partition" >&2; exit 1;
        }
        lsblk -nrpo NAME "$DISK" | grep -Fx "$partition" >/dev/null || {
            echo "$partition is not on selected disk $DISK" >&2; exit 1;
        }
        [ -z "$(lsblk -dnro MOUNTPOINT "$partition")" ] || {
            echo "refusing mounted partition: $partition" >&2; exit 1;
        }
    done
    [ "$ROOT_PART" != "$EFI_PART" ] || { echo "root and EFI partitions must differ" >&2; exit 2; }

    SELECTED_PARTS=" $ROOT_PART"
    [ -z "$EFI_PART" ] || SELECTED_PARTS="$SELECTED_PARTS $EFI_PART"
    SELECTED_PARTS="$SELECTED_PARTS "
    EXTRA_MOUNTPOINTS=" "
    while IFS=' ' read -r partition mountpoint action extra; do
        case "$partition" in ''|\#*) continue ;; esac
        [ -z "$extra" ] || { echo "invalid mount-file row: too many fields" >&2; exit 2; }
        case "$mountpoint" in
            /home|/var|/opt|/srv|/usr) ;;
            *) echo "unsupported custom mountpoint: $mountpoint" >&2; exit 2 ;;
        esac
        case "$action" in format|keep) ;; *) echo "mount action must be format or keep" >&2; exit 2 ;; esac
        if [ "$action" = keep ] && { [ "$mountpoint" = /usr ] || [ "$mountpoint" = /var ]; }; then
            echo "$mountpoint must be formatted for a clean system installation" >&2
            exit 2
        fi
        case "$SELECTED_PARTS" in
            *" $partition "*) echo "partition is assigned more than once: $partition" >&2; exit 2 ;;
        esac
        case "$EXTRA_MOUNTPOINTS" in
            *" $mountpoint "*) echo "mountpoint is assigned more than once: $mountpoint" >&2; exit 2 ;;
        esac
        case "$partition" in /dev/*) ;; *) echo "invalid partition path: $partition" >&2; exit 2 ;; esac
        [ -b "$partition" ] || { echo "not a block partition: $partition" >&2; exit 1; }
        [ "$(lsblk -dnro TYPE "$partition")" = part ] || {
            echo "not a partition: $partition" >&2; exit 1;
        }
        lsblk -nrpo NAME "$DISK" | grep -Fx "$partition" >/dev/null || {
            echo "$partition is not on selected disk $DISK" >&2; exit 1;
        }
        [ -z "$(lsblk -dnro MOUNTPOINT "$partition")" ] || {
            echo "refusing mounted partition: $partition" >&2; exit 1;
        }
        if [ "$action" = keep ] && [ "$(blkid -o value -s TYPE "$partition")" != ext2 ]; then
            echo "kept Linux data partitions must already be ext2: $partition" >&2
            exit 1
        fi
        SELECTED_PARTS="$SELECTED_PARTS$partition "
        EXTRA_MOUNTPOINTS="$EXTRA_MOUNTPOINTS$mountpoint "
        [ "$action" != keep ] || PRESERVE_MOUNTPOINTS="$PRESERVE_MOUNTPOINTS$mountpoint "
    done < "$MOUNT_FILE"
    if [ "$BOOT_MODE" = uefi ] && [ "$EFI_FORMAT" = keep ] &&
       [ "$(blkid -o value -s TYPE "$EFI_PART")" != vfat ]; then
        echo "kept EFI partition must already be FAT32: $EFI_PART" >&2
        exit 1
    fi
fi

# Verify the boot medium before partitioning. Only unmount mounts made here.
MEDIA_MOUNTED=0
TARGET_MOUNTED=0
EFI_MOUNTED=0
BIND_MOUNTED=
EXTRA_MOUNTED=
cleanup_mounts() {
    cleanup_status=0
    remaining_binds=
    for bind_name in $BIND_MOUNTED; do
        if umount "$MNT/$bind_name"; then :
        else
            echo "warning: could not unmount $MNT/$bind_name" >&2
            cleanup_status=1
            remaining_binds="$remaining_binds $bind_name"
        fi
    done
    BIND_MOUNTED=$remaining_binds
    if [ "$EFI_MOUNTED" -eq 1 ]; then
        if umount "$MNT/boot/efi"; then EFI_MOUNTED=0
        else
            echo "warning: could not unmount $MNT/boot/efi" >&2
            cleanup_status=1
        fi
    fi
    remaining_mounts=
    for mount_name in $EXTRA_MOUNTED; do
        if umount "$MNT$mount_name"; then :
        else
            echo "warning: could not unmount $MNT$mount_name" >&2
            cleanup_status=1
            remaining_mounts="$remaining_mounts $mount_name"
        fi
    done
    EXTRA_MOUNTED=$remaining_mounts
    if [ "$TARGET_MOUNTED" -eq 1 ]; then
        if umount "$MNT"; then TARGET_MOUNTED=0
        else
            echo "warning: could not unmount $MNT" >&2
            cleanup_status=1
        fi
    fi
    if [ "$MEDIA_MOUNTED" -eq 1 ]; then
        if umount "$MEDIA"; then MEDIA_MOUNTED=0
        else
            echo "warning: could not unmount $MEDIA" >&2
            cleanup_status=1
        fi
    fi
    return "$cleanup_status"
}
trap cleanup_mounts EXIT HUP INT TERM

mount -t iso9660 /dev/sr0 "$MEDIA" || mount -t iso9660 /dev/sr1 "$MEDIA" || {
    echo "cannot mount AxonOS boot media" >&2
    exit 1
}
MEDIA_MOUNTED=1
[ -f "$MEDIA/boot/axon" ] || {
    echo "boot media does not contain Linux-protocol image /boot/axon" >&2
    exit 1
}
[ -f "$MEDIA/boot/initfs.sfs" ] || {
    echo "boot media does not contain /boot/initfs.sfs" >&2
    exit 1
}

echo "Installation target: $DISK ($BOOT_MODE)"
echo "Hostname: $HOSTNAME"
echo "Layout: $LAYOUT"
echo "Mirror: $MIRROR"
echo "System locale: $LOCALE"
echo "Desktop: $DESKTOP"
if [ -n "$PROXY" ]; then
    echo "System proxy: configured"
else
    echo "System proxy: disabled"
fi
if [ "$LAYOUT" = guided ] && [ "$BOOT_MODE" = uefi ]; then
    echo "Partitions: $EFI_PART (512 MiB EFI), $ROOT_PART (ext2 root)"
    echo "Creating GPT layout on $DISK"
    sfdisk --wipe always "$DISK" <<EOF
label: gpt
unit: sectors

start=2048, size=1048576, type=U, name="AXONEFI"
start=1050624, type=L, name="AXONROOT"
EOF
elif [ "$LAYOUT" = guided ]; then
    echo "Partition: $ROOT_PART (ext2 root)"
    echo "Creating BIOS/MBR layout on $DISK"
    sfdisk --wipe always "$DISK" <<EOF
label: dos
unit: sectors

start=2048, type=83, bootable
EOF
fi

if [ "$LAYOUT" = guided ]; then
    blockdev --rereadpt "$DISK" || {
        echo "partition table reread failed; installation stopped" >&2
        exit 1
    }
fi

[ -b "$ROOT_PART" ] || {
    echo "kernel did not publish $ROOT_PART; reboot and retry" >&2
    exit 1
}
if [ "$BOOT_MODE" = uefi ] && [ ! -b "$EFI_PART" ]; then
    echo "kernel did not publish EFI partition $EFI_PART; reboot and retry" >&2
    exit 1
fi

mkfs.ext2 -F -b 4096 -L AXONROOT "$ROOT_PART"
if [ "$BOOT_MODE" = uefi ] && [ "$EFI_FORMAT" = format ]; then
    mkfs.vfat -F 32 -n AXONEFI "$EFI_PART"
fi
mount -t ext2 "$ROOT_PART" "$MNT"
TARGET_MOUNTED=1

if [ "$LAYOUT" = custom ]; then
    while IFS=' ' read -r partition mountpoint action extra; do
        case "$partition" in ''|\#*) continue ;; esac
        if [ "$action" = format ]; then
            label=$(printf '%s' "$mountpoint" | tr -cd 'A-Za-z0-9' | cut -c1-16)
            [ -n "$label" ] || label=AXONDATA
            mkfs.ext2 -F -b 4096 -L "$label" "$partition"
        fi
        mkdir -p "$MNT$mountpoint"
        mount -t ext2 "$partition" "$MNT$mountpoint"
        EXTRA_MOUNTED="$mountpoint $EXTRA_MOUNTED"
    done < "$MOUNT_FILE"
fi

echo "Preparing virtual filesystems"
for dir in dev proc run sys tmp mnt media cdrom; do
    mkdir -p "$MNT/$dir"
    chmod 0755 "$MNT/$dir"
done
chmod 1777 "$MNT/tmp"

echo "Copying live AxonOS filesystem; every copied path is printed:"
for dir in bin boot etc home lib lib64 opt root sbin srv usr var; do
    case "$PRESERVE_MOUNTPOINTS" in *" /$dir "*) continue ;; esac
    [ -e "/$dir" ] || continue
    cp -av "/$dir" "$MNT"/
done

echo "Installing Linux-protocol kernel and initfs from the boot media"
mkdir -p "$MNT/boot"
cp -av "$MEDIA/boot/axon" "$MNT/boot/axon"
cp -av "$MEDIA/boot/initfs.sfs" "$MNT/boot/initfs.sfs"

if [ "$BOOT_MODE" = uefi ]; then
    mkdir -p "$MNT/boot/efi"
    mount -t vfat "$EFI_PART" "$MNT/boot/efi"
    EFI_MOUNTED=1
fi

echo "Writing hostname and proxy configuration"
printf '%s\n' "$HOSTNAME" > "$MNT/etc/hostname"
if [ -f "$MNT/etc/hosts" ]; then
    sed '/^[[:space:]]*127\.0\.1\.1[[:space:]]/d' "$MNT/etc/hosts" > "$MNT/etc/hosts.axon-install"
    mv "$MNT/etc/hosts.axon-install" "$MNT/etc/hosts"
fi
printf '127.0.1.1 %s\n' "$HOSTNAME" >> "$MNT/etc/hosts"

mkdir -p "$MNT/etc/apt/sources.list.d"
rm -f "$MNT/etc/apt/sources.list" "$MNT/etc/apt/sources.list.d/"*.list \
    "$MNT/etc/apt/sources.list.d/"*.sources
cat > "$MNT/etc/apt/sources.list.d/axon-install.sources" <<EOF
Types: deb
URIs: $MIRROR
Suites: trixie trixie-updates
Components: main contrib non-free-firmware
Signed-By: /usr/share/keyrings/debian-archive-keyring.pgp

Types: deb
URIs: https://security.debian.org/debian-security
Suites: trixie-security
Components: main contrib non-free-firmware
Signed-By: /usr/share/keyrings/debian-archive-keyring.pgp
EOF

mkdir -p "$MNT/etc/apt/apt.conf.d"
if [ -n "$PROXY" ]; then
    ENV_FILE="$MNT/etc/environment"
    ENV_TMP="$MNT/etc/environment.axon-install"
    if [ -f "$ENV_FILE" ]; then
        sed \
            -e '/^[[:space:]]*http_proxy[[:space:]]*=/d' \
            -e '/^[[:space:]]*https_proxy[[:space:]]*=/d' \
            -e '/^[[:space:]]*HTTP_PROXY[[:space:]]*=/d' \
            -e '/^[[:space:]]*HTTPS_PROXY[[:space:]]*=/d' \
            "$ENV_FILE" > "$ENV_TMP"
    else
        : > "$ENV_TMP"
    fi
    printf 'http_proxy=%s\nhttps_proxy=%s\nHTTP_PROXY=%s\nHTTPS_PROXY=%s\n' \
        "$PROXY" "$PROXY" "$PROXY" "$PROXY" >> "$ENV_TMP"
    mv "$ENV_TMP" "$ENV_FILE"
    printf 'Acquire::http::Proxy "%s";\nAcquire::https::Proxy "%s";\n' \
        "$PROXY" "$PROXY" > "$MNT/etc/apt/apt.conf.d/80axon-proxy"
else
    rm -f "$MNT/etc/apt/apt.conf.d/80axon-proxy"
    if [ -f "$MNT/etc/environment" ]; then
        sed \
            -e '/^[[:space:]]*http_proxy[[:space:]]*=/d' \
            -e '/^[[:space:]]*https_proxy[[:space:]]*=/d' \
            -e '/^[[:space:]]*HTTP_PROXY[[:space:]]*=/d' \
            -e '/^[[:space:]]*HTTPS_PROXY[[:space:]]*=/d' \
            "$MNT/etc/environment" > "$MNT/etc/environment.axon-install"
        mv "$MNT/etc/environment.axon-install" "$MNT/etc/environment"
    fi
fi

if [ -r /run/systemd/resolve/resolv.conf ]; then
    cp /run/systemd/resolve/resolv.conf "$MNT/etc/resolv.conf.axon-install"
    rm -f "$MNT/etc/resolv.conf"
    mv "$MNT/etc/resolv.conf.axon-install" "$MNT/etc/resolv.conf"
elif [ -r /etc/resolv.conf ]; then
    cp -L /etc/resolv.conf "$MNT/etc/resolv.conf.axon-install"
    rm -f "$MNT/etc/resolv.conf"
    mv "$MNT/etc/resolv.conf.axon-install" "$MNT/etc/resolv.conf"
fi

cat > "$MNT/etc/fstab" <<EOF
# <file system>	<mount point>	<type>	<options>	<dump>	<pass>
$ROOT_PART	/	ext2	defaults	0	1
EOF
if [ "$LAYOUT" = custom ]; then
    while IFS=' ' read -r partition mountpoint action extra; do
        case "$partition" in ''|\#*) continue ;; esac
        printf '%s\t%s\text2\tdefaults\t0\t2\n' "$partition" "$mountpoint" >> "$MNT/etc/fstab"
    done < "$MOUNT_FILE"
fi
if [ "$BOOT_MODE" = uefi ]; then
    printf '%s\t/boot/efi\tvfat\tdefaults\t0\t2\n' "$EFI_PART" >> "$MNT/etc/fstab"
fi
cat >> "$MNT/etc/fstab" <<EOF
proc	/proc	proc	defaults	0	0
sysfs	/sys	sysfs	defaults	0	0
tmpfs	/run	tmpfs	mode=0755,nosuid,nodev	0	0
tmpfs	/tmp	tmpfs	mode=1777,nosuid,nodev	0	0
EOF

if [ -f "$MNT/etc/locale.gen" ]; then
    : > "$MNT/etc/locale.gen"
fi
printf '%s UTF-8\n' "$LOCALE" >> "$MNT/etc/locale.gen"
mkdir -p "$MNT/etc/default"
printf 'LANG=%s\n' "$LOCALE" > "$MNT/etc/default/locale"

mount --bind /dev "$MNT/dev"
BIND_MOUNTED="dev $BIND_MOUNTED"
mount --bind /proc "$MNT/proc"
BIND_MOUNTED="proc $BIND_MOUNTED"
mount --bind /sys "$MNT/sys"
BIND_MOUNTED="sys $BIND_MOUNTED"

install_packages="locales"
case "$DESKTOP" in
    gnome) install_packages="$install_packages task-gnome-desktop" ;;
    kde) install_packages="$install_packages task-kde-desktop" ;;
    xfce) install_packages="$install_packages task-xfce-desktop" ;;
    cinnamon) install_packages="$install_packages task-cinnamon-desktop" ;;
    mate) install_packages="$install_packages task-mate-desktop" ;;
    lxde) install_packages="$install_packages task-lxde-desktop" ;;
    lxqt) install_packages="$install_packages task-lxqt-desktop" ;;
    gnome-flashback) install_packages="$install_packages task-gnome-desktop gnome-session-flashback" ;;
esac
case ",$SERVICES," in *,ssh,*) install_packages="$install_packages openssh-server" ;; esac
case ",$SERVICES," in *,web,*) install_packages="$install_packages apache2" ;; esac
old_ifs=$IFS
IFS=,
set -f
set -- $PACKAGES
for package in "$@"; do install_packages="$install_packages $package"; done
IFS=$old_ifs
set -- $install_packages

policy="$MNT/usr/sbin/policy-rc.d"
policy_backup="$MNT/usr/sbin/policy-rc.d.axon-install-backup"
if [ -e "$policy" ] || [ -L "$policy" ]; then
    [ ! -e "$policy_backup" ] && [ ! -L "$policy_backup" ] || {
        echo "refusing existing policy backup: $policy_backup" >&2
        exit 1
    }
    cp -a "$policy" "$policy_backup"
    HAD_POLICY=1
else
    HAD_POLICY=0
fi
restore_policy() {
    rm -f "$policy"
    if [ "$HAD_POLICY" -eq 1 ]; then mv "$policy_backup" "$policy"; fi
}
trap 'restore_policy; cleanup_mounts' EXIT HUP INT TERM
printf '#!/bin/sh\nexit 101\n' > "$policy"
chmod 0755 "$policy"

echo "Refreshing Debian package indexes from the selected mirror"
rm -f "$MNT"/var/lib/apt/lists/* "$MNT"/var/lib/apt/lists/partial/*
chroot "$MNT" /usr/bin/env DEBIAN_FRONTEND=noninteractive \
    /usr/bin/apt-get -o APT::Sandbox::User=root -o APT::Sandbox::Seccomp=false \
    -o APT::Update::Error-Mode=any update
echo "Installing base locale and selected packages"
if [ "$DESKTOP" = none ]; then
    chroot "$MNT" /usr/bin/env DEBIAN_FRONTEND=noninteractive \
        /usr/bin/apt-get -o APT::Sandbox::User=root -o APT::Sandbox::Seccomp=false \
        -y --no-install-recommends install "$@"
else
    chroot "$MNT" /usr/bin/env DEBIAN_FRONTEND=noninteractive \
        /usr/bin/apt-get -o APT::Sandbox::User=root -o APT::Sandbox::Seccomp=false \
        -o APT::Install-Recommends=true -y install "$@"
fi
rm -f "$policy"
if [ "$HAD_POLICY" -eq 1 ]; then mv "$policy_backup" "$policy"; fi
HAD_POLICY=0
chroot "$MNT" /usr/sbin/locale-gen "$LOCALE"
if [ "$DESKTOP" = none ]; then
    /usr/bin/systemctl --root="$MNT" set-default multi-user.target
else
    /usr/bin/systemctl --root="$MNT" set-default graphical.target
fi
case ",$SERVICES," in
    *,ssh,*) /usr/bin/systemctl --root="$MNT" enable ssh.service ;;
esac
case ",$SERVICES," in
    *,web,*) /usr/bin/systemctl --root="$MNT" enable apache2.service ;;
esac
old_ifs=$IFS
IFS=,
set -- $EXTRA_SERVICES
for unit in "$@"; do
    /usr/bin/systemctl --root="$MNT" enable "$unit"
done
IFS=$old_ifs

mkdir -p "$MNT/boot/grub"
cat > "$MNT/boot/grub/grub.cfg" <<EOF
set default=0
set timeout=5
insmod ext2
menuentry "AxonOS (persistent root)" {
    linux /boot/axon root=$ROOT_PART axon.init=systemd systemd.log_target=null systemd.log_level=emerg systemd.log_color=true systemd.show_status=true
    initrd /boot/initfs.sfs
    echo "Booting AxonOS from $ROOT_PART..."
    boot
}
EOF

if [ "$BOOT_MODE" = uefi ]; then
    echo "Installing GRUB x86_64 UEFI removable fallback loader"
    grub-install --target=x86_64-efi --efi-directory="$MNT/boot/efi" \
        --boot-directory="$MNT/boot" --removable --no-nvram --recheck
else
    echo "Installing GRUB BIOS bootloader (this does not change the x86-64 kernel)"
    grub-install --target=i386-pc --boot-directory="$MNT/boot" --recheck "$DISK"
fi

sync
if ! cleanup_mounts; then
    echo "installation failed: one or more filesystems could not be unmounted" >&2
    exit 1
fi
trap - EXIT HUP INT TERM
rmdir "$MNT" "$MEDIA" 2>/dev/null || true
echo "Installation complete. Remove the live media and boot from $DISK."
