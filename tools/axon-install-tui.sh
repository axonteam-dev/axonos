#!/bin/sh
set -u

BACKEND=/usr/local/sbin/axon-install
TITLE='AxonOS installer'
export TERM="${TERM:-linux}"

if ! command -v dialog >/dev/null 2>&1; then
    echo "axon-install-tui: dialog is not installed" >&2
    exit 1
fi

if [ "$(id -u)" != 0 ]; then
    dialog --title "$TITLE" --msgbox "Run this installer as root." 7 60
    exit 1
fi

language=$(dialog --stdout --title "$TITLE" --default-item "${AXON_INSTALL_LANGUAGE:-en}" \
    --menu "Installer language / Язык установщика" 10 68 2 \
    en "English" ru "Русский") || exit 1
case "$language" in
    ru)
        TITLE='Установка AxonOS'
        text_disk='Введите диск для установки (например, /dev/sda или /dev/nvme0n1):'
        text_layout='Режим разметки: автоматический для новичков или ручное назначение разделов?'
        text_guided='Автоматически: весь диск будет очищен; система займёт один ext2-раздел.'
        text_custom='Вручную: существующие разделы; диск целиком не очищается.'
        text_host='Имя компьютера (латинские буквы, цифры и дефисы):'
        text_locale='Выберите системную локаль:'
        text_mirror='URL зеркала Debian Trixie (путь репозитория, например https://deb.debian.org/debian):'
        text_proxy='HTTP/HTTPS-прокси или пустая строка, если он не нужен:'
        text_desktop='Окружение рабочего стола. По умолчанию — только консоль:'
        text_none='Без DE (только консоль)'
        text_services='Дополнительные сервисы:'
        text_packages='Дополнительные пакеты Debian через запятую (необязательно):'
        text_units='Дополнительные systemd-службы через запятую (необязательно, например cups.service):'
        text_confirm='Для продолжения введите INSTALL. До этого диск не изменяется.'
        text_start='Начинаю установку. Для ручной разметки сохраняются только выбранные разделы.'
        text_done='Установка завершена. Извлеките LiveCD и перезагрузите компьютер.'
        text_fail='Установка не завершена. Проверьте сообщения выше; диск может быть не загружаемым.'
        text_custom_root='Введите раздел для корневой системы (будет отформатирован в ext2):'
        text_custom_efi='Введите EFI-раздел FAT32:'
        text_efi_action='EFI-раздел форматировать или сохранить?'
        text_mounts='Ручные разделы: строки PARTITION MOUNTPOINT format|keep. Разрешены /home, /var, /opt, /srv, /usr; /var и /usr нужно форматировать.'
        text_mount_keep='форматировать'
        text_mount_format='сохранить существующий ext2'
        text_summary='Проверьте параметры установки. При ручном режиме форматируется корневой раздел и только явно отмеченные разделы.'
        text_guided_confirm='Для автоматической разметки введите точный путь к диску:'
        text_disk_error='Укажите доступный целый диск, например /dev/sda.'
        text_root_error='Системная локаль locales не найдена в LiveCD.'
        text_locale_error='Список локалей Debian отсутствует.'
        text_mirror_error='Зеркало должно начинаться с http:// или https://.'
        text_default='По умолчанию'
        ;;
    *)
        language=en
        text_disk='Enter the installation disk (for example /dev/sda or /dev/nvme0n1):'
        text_layout='Partitioning mode: automatic for beginners or manual partition assignment?'
        text_guided='Automatic: erase the whole disk; install onto one ext2 root partition.'
        text_custom='Manual: use existing partitions; the whole disk is not erased.'
        text_host='Computer hostname (ASCII letters, digits and hyphens):'
        text_locale='Choose the system locale:'
        text_mirror='Debian Trixie mirror URL (repository path, e.g. https://deb.debian.org/debian):'
        text_proxy='HTTP/HTTPS proxy, or leave empty if unused:'
        text_desktop='Desktop environment. The default is console only:'
        text_none='No desktop (console only)'
        text_services='Optional services:'
        text_packages='Additional Debian packages, comma-separated (optional):'
        text_units='Additional systemd services, comma-separated (optional, e.g. cups.service):'
        text_confirm='Type INSTALL to continue. The disk is not changed before confirmation.'
        text_start='Starting installation. In manual mode, only selected partitions are touched.'
        text_done='Installation complete. Remove the LiveCD and reboot.'
        text_fail='Installation did not complete. Review the output above; the disk may not boot.'
        text_custom_root='Enter the root partition (it will be formatted as ext2):'
        text_custom_efi='Enter the FAT32 EFI partition:'
        text_efi_action='Format or keep the EFI partition?'
        text_mounts='Custom partitions: rows PARTITION MOUNTPOINT format|keep. Allowed: /home, /var, /opt, /srv, /usr; /var and /usr must be formatted.'
        text_mount_keep='format'
        text_mount_format='keep existing ext2'
        text_summary='Review the installation settings. Manual mode formats root and only partitions explicitly marked format.'
        text_guided_confirm='Type the exact disk path to confirm automatic partitioning:'
        text_disk_error='Select an available whole disk, for example /dev/sda.'
        text_root_error='The LiveCD does not contain the Debian locales package.'
        text_locale_error='The Debian locale list is missing.'
        text_mirror_error='Mirror URL must start with http:// or https://.'
        text_default='Default'
        ;;
esac

if [ ! -r /usr/share/i18n/SUPPORTED ]; then
    dialog --title "$TITLE" --msgbox "$text_locale_error" 7 68
    exit 1
fi

disk=$(dialog --stdout --title "$TITLE" \
    --inputbox "$text_disk" 9 78 "${AXON_INSTALL_DISK:-/dev/sda}") || exit 1
case "$disk" in /dev/*) ;; *) dialog --title "$TITLE" --msgbox "$text_disk_error" 7 68; exit 1 ;; esac
if [ ! -b "$disk" ] || [ "$(lsblk -dnro TYPE "$disk" 2>/dev/null)" != disk ]; then
    dialog --title "$TITLE" --msgbox "$text_disk_error" 7 68
    exit 1
fi

layout=$(dialog --stdout --title "$TITLE" --default-item guided --menu "$text_layout" \
    11 78 2 guided "$text_guided" custom "$text_custom") || exit 1
hostname=$(dialog --stdout --title "$TITLE" \
    --inputbox "$text_host" 8 72 "${AXON_INSTALL_HOSTNAME:-axon}") || exit 1

default_locale=${AXON_INSTALL_LOCALE:-en_US.UTF-8}
if ! grep -Fx "$default_locale UTF-8" /usr/share/i18n/SUPPORTED >/dev/null; then
    default_locale=en_US.UTF-8
fi
set --
while read -r locale_name locale_encoding; do
    [ "$locale_encoding" = UTF-8 ] || continue
    set -- "$@" "$locale_name" "$locale_name"
done < /usr/share/i18n/SUPPORTED
locale=$(dialog --stdout --title "$TITLE" --default-item "$default_locale" \
    --menu "$text_locale" 20 78 12 "$@") || exit 1

mirror=$(dialog --stdout --title "$TITLE" \
    --inputbox "$text_mirror" 9 78 "${AXON_INSTALL_MIRROR:-https://deb.debian.org/debian}") || exit 1
case "$mirror" in
    http://?*|https://?*) ;;
    *) dialog --title "$TITLE" --msgbox "$text_mirror_error" 7 68; exit 1 ;;
esac
case "$mirror" in *[!A-Za-z0-9._:/+-]*)
    dialog --title "$TITLE" --msgbox "$text_mirror_error" 7 68
    exit 1 ;;
esac
proxy=$(dialog --stdout --title "$TITLE" \
    --inputbox "$text_proxy" 8 78 "${AXON_INSTALL_PROXY:-}") || exit 1

set --
set -- "$@" none "$text_none" gnome GNOME kde "KDE Plasma" \
    xfce XFCE cinnamon Cinnamon mate MATE lxde LXDE lxqt LXQt \
    gnome-flashback "GNOME Flashback"
desktop=$(dialog --stdout --title "$TITLE" --default-item none \
    --menu "$text_desktop" 18 76 9 "$@") || exit 1

services=$(dialog --stdout --separate-output --title "$TITLE" \
    --checklist "$text_services" 12 70 2 \
    ssh "OpenSSH server" off web "Apache web server" off) || exit 1
services=$(printf '%s\n' "$services" | tr '\n' ',' | sed 's/,$//')
packages=$(dialog --stdout --title "$TITLE" \
    --inputbox "$text_packages" 8 78 "${AXON_INSTALL_PACKAGES:-}") || exit 1
units=$(dialog --stdout --title "$TITLE" \
    --inputbox "$text_units" 8 78 "${AXON_INSTALL_SERVICES:-}") || exit 1

mount_file=
root_part=
efi_part=
efi_format=format
if [ "$layout" = custom ]; then
    partition_table=$(lsblk -lnpo NAME,SIZE,FSTYPE,TYPE "$disk")
    root_part=$(dialog --stdout --title "$TITLE" \
        --inputbox "$partition_table\n\n$text_custom_root" 16 78 "${AXON_INSTALL_ROOT_PARTITION:-}") || exit 1
    if [ -d /sys/firmware/efi ]; then
        efi_part=$(dialog --stdout --title "$TITLE" \
            --inputbox "$partition_table\n\n$text_custom_efi" 16 78 "${AXON_INSTALL_EFI_PARTITION:-}") || exit 1
        efi_action=$(dialog --stdout --title "$TITLE" --default-item format \
            --menu "$text_efi_action" 9 65 2 format "$text_mount_keep" keep "$text_mount_format") || exit 1
        efi_format=$efi_action
    fi
    mount_file=$(mktemp /tmp/axon-install-mounts.XXXXXX) || exit 1
    trap 'rm -f "$mount_file"' EXIT HUP INT TERM
    {
        printf '# PARTITION MOUNTPOINT ACTION\n'
        printf '# Example: /dev/sda3 /home keep\n'
        printf '# Example: /dev/sda4 /var format\n'
    } > "$mount_file"
    dialog --title "$TITLE" --editbox "$mount_file" 20 80 || exit 1
fi

if [ "$layout" = guided ]; then
    root_part=''
    if [ -d /sys/firmware/efi ]; then
        case "$disk" in *[0-9]) efi_part=${disk}p1; root_part=${disk}p2 ;; *) efi_part=${disk}1; root_part=${disk}2 ;; esac
    else
        case "$disk" in *[0-9]) root_part=${disk}p1 ;; *) root_part=${disk}1 ;; esac
    fi
    layout_summary="$text_guided"
else
    layout_summary="$text_custom
Disk: $disk
Root: $root_part (ext2, format)"
    if [ -n "$efi_part" ]; then layout_summary="$layout_summary
EFI: $efi_part ($efi_format)"; fi
    layout_summary="$layout_summary
$(cat "$mount_file")"
fi

if [ "$layout" = guided ]; then
    confirmation=$(dialog --stdout --title "$TITLE" \
        --inputbox "$text_guided_confirm\n\n$disk\n\n$layout_summary" 12 78) || exit 1
    [ "$confirmation" = "$disk" ] || exit 1
else
    confirmation=$(dialog --stdout --title "$TITLE" \
        --inputbox "$text_confirm\n\n$layout_summary" 19 80) || exit 1
    [ "$confirmation" = INSTALL ] || exit 1
fi

summary="$text_summary
Disk: $disk
Hostname: $hostname
Locale: $locale
Mirror: $mirror
Desktop: $desktop
Services: ${services:-none}
Packages: ${packages:-none}
Proxy: ${proxy:-disabled}
$layout_summary"
dialog --title "$TITLE" --yesno "$summary" 22 80 || exit 1
dialog --clear
printf '%s\n' "$text_start"

set -- --disk "$disk" --hostname "$hostname" --proxy "$proxy" \
    --layout "$layout" --mirror "$mirror" --locale "$locale" \
    --desktop "$desktop" --packages "$packages" --services "$services" \
    --enable-services "$units" --yes-wipe
if [ "$layout" = custom ]; then
    set -- "$@" --root-partition "$root_part" --mount-file "$mount_file" \
        --efi-partition "$efi_part" --efi-format "$efi_format"
fi
if "$BACKEND" "$@"; then
    printf '%s\n' "$text_done"
else
    result=$?
    printf '%s\n' "$text_fail (status $result)" >&2
    exit "$result"
fi
