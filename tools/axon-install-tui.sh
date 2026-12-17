#!/bin/sh
# Text-mode frontend only. Never bypass the disk installer's release gate.
set -u

BACKEND=/usr/local/sbin/axon-install
TITLE='AxonOS installer (experimental)'
export TERM="${TERM:-linux}"

if ! command -v dialog >/dev/null 2>&1; then
    echo "axon-install-tui: dialog is not installed" >&2
    exit 1
fi

if [ "$(id -u)" != 0 ]; then
    dialog --title "$TITLE" --msgbox "Run this installer as root." 7 60
    exit 1
fi

set --
for disk in /dev/sd[a-z] /dev/vd[a-z]; do
    [ -b "$disk" ] || continue
    set -- "$@" "$disk" "Whole disk (all data will be erased)"
done
if [ "$#" -eq 0 ]; then
    dialog --title "$TITLE" --msgbox \
        "No supported whole disk found. Attach a separate test disk and retry." 8 68
    exit 1
fi

disk=$(dialog --stdout --title "$TITLE" \
    --menu "Choose a whole disk. ALL data on it will be erased.\nBIOS/MBR only. Installation is currently disabled until verified." \
    14 76 5 "$@") || exit 1
case "$disk" in
    /dev/sd[a-z]|/dev/vd[a-z]) ;;
    *) dialog --title "$TITLE" --msgbox "Invalid disk selection." 6 50; exit 1 ;;
esac
if [ ! -b "$disk" ]; then
    dialog --title "$TITLE" --msgbox "The selected block device is unavailable." 7 60
    exit 1
fi

confirmation=$(dialog --stdout --title "$TITLE" \
    --inputbox "DANGER: $disk will be erased.\nType its exact path to confirm:" 9 70) || exit 1
if [ "$confirmation" != "$disk" ]; then
    dialog --title "$TITLE" --msgbox "Confirmation did not match. Nothing was changed." 7 68
    exit 1
fi
dialog --title "$TITLE" --defaultno --yesno \
    "Final confirmation: erase ALL data on $disk?\nThe disk installation backend is currently blocked." 9 72 || exit 1

dialog --clear
printf '%s\n' "Starting installer for $disk. Output follows:"
if "$BACKEND" --disk "$disk" --yes-wipe; then
    dialog --title "$TITLE" --msgbox "Installer finished. Check the installation before using it." 7 70
else
    result=$?
    dialog --title "$TITLE" --msgbox \
        "Installation did not complete (status $result).\nReview the console output. No successful installation is claimed." 8 72
    exit "$result"
fi
