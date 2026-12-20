# Building AxonOS

AxonOS uses GNU Make (version 4.3 or newer), like the Linux kernel. The executable
`configure` and `compile` files are Bash scripts, not binaries to compile. CMake
is not required. Python 3 generates the configuration headers.

### Kernel configuration

The existing `config.cfg` remains the default until a Kconfig file is created
for the selected `BUILD_DIR`. The interactive frontend is Linux's original
`mconf`/lxdialog, built locally as a host tool; it requires a C compiler and
ncurses development headers, not kconfiglib or network access. For example:

```bash
make menuconfig
make -j8 kernel
```

On first use, `menuconfig` imports `config.cfg` into `build/.config` without
modifying the original. Later kernel builds use `build/.config` automatically.
`make olddefconfig` updates an existing Kconfig file non-interactively; both
commands use the bundled host tools. Use the same `BUILD_DIR` for configuration and
build. To use a legacy file explicitly, pass `CONFIG_FILE=config.cfg` or
`CONFIG_FILE=config.production.cfg`. Unknown legacy settings and `m` values
cause import to stop instead of silently changing the configuration.

Kconfig supports built-in boolean and selected module settings. A narrow Linux 6.6
LTS x86-64 module ABI is available (`init_module`/`finit_module` for ET_REL
`.ko` objects with a curated export table), but it is **not** compatibility with
arbitrary Linux modules or drivers. Selecting an experimental option does not
mean it is safe: SMP, high-memory paths and Intel framebuffer takeover remain
experimental. SMP is disabled in the default and production configurations:
enabling it can corrupt memory or data until remote TLB invalidation and other
SMP synchronization are implemented. The graphical menu requires an interactive
terminal; ordinary `make kernel` with an existing configuration does not require
ncurses. Some historical settings have no current kernel consumer and are
explicitly labelled as having no effect in the menu. This initial Kconfig
integration does not yet omit all disabled drivers from the linked image.
The bundled Kconfig host tools retain their GPL-2.0 licenses and are not linked
into the Axon kernel; see `third_party/kconfig/README.axonos`.

Existing `build/.config` files are not changed by the new defaults; explicitly
disable experimental SMP in those configurations and rebuild. This does not
make the kernel production-ready. Raw block-device `fsync` and `fdatasync`
request a cache flush on supported AHCI, NVMe and SCSI devices. Filesystem
data and metadata synchronization is not implemented for persistent
filesystems, so those calls return `EOPNOTSUPP` there. RAMFS, tmpfs, and the
RAM-backed live-root overlay accept `fsync`, but remain volatile. `sync` does
not guarantee durable storage.
Concurrent disk requests currently fail rather than wait when the shared I/O
guard is busy. Do not rely on this kernel for persistent data without
independent backups.

On PVSCSI, command data uses a controller-owned bounce buffer. A timeout or
unexpected completion quarantines the controller instead of reusing memory
that may still be a DMA target; NVMe and LSI MPT likewise quarantine uncertain
queues, and AHCI disables a port after a command error. These are fail-closed
measures, not controller reset/recovery or a durability guarantee. The optional
disposable QEMU block probe is documented in `tools/server-block-lab/README.md`.

On Debian/Ubuntu:

```bash
sudo apt-get install build-essential nasm lz4 python3 libncurses-dev pkg-config grub-pc-bin grub-common xorriso mtools openssl ca-certificates wget
./configure
./compile
```

The default output is `build/axonos.iso`. The tracked `iso/boot/initfs.sfs` is
used without downloading a root filesystem. If it is missing, `make archive`
uses a local initfs image and otherwise fails with an explicit error. There is
no automatic download of unverified archives. Converting a CPIO image currently
requires Docker or Podman (see `tools/mkinitfs-squashfs.sh`).

After the first successful ISO build, the prepared `build/axonos.sfs` is reused
when the staged Debian root, source initfs, preparation scripts, and included
kernel module are unchanged. Rebuilding only the kernel therefore repacks the
ISO without recompressing the root filesystem. The first build after upgrading
to this cache still creates the archive once. To deliberately regenerate it,
run `REBUILD_INITFS=1 make iso`. The cache is verified before use; changing
`GLIBC_ROOTFS` or its contents also triggers a rebuild.

To update an installed system's kernel without reinstalling, rebuild the live ISO,
boot it, and run `axon-update-kernel /dev/sda1` as root for a BIOS install or
`axon-update-kernel /dev/sda2` for a UEFI install. The helper copies `/boot/axon`
from the live CD to the installed root partition and keeps a timestamped backup
in `/boot`; it does not repartition or format the disk.

To observe the kernel and active text console in a terminal without a QEMU
monitor or attached host disk, run `make run-serial QEMU_ACCEL=`. The console
mirrors output to COM1; it is not yet a serial login or a general capture of
graphical framebuffer output. Stop QEMU with Ctrl-C.

The Python QEMU lab runners show a GTK guest window when `DISPLAY` or
`WAYLAND_DISPLAY` is set; without a desktop they run headless. They still
capture serial output and close the test VM when it finishes. Override this
with `AXON_QEMU_DISPLAY=none` for unattended runs or `AXON_QEMU_DISPLAY=sdl`
when GTK is unavailable. This changes only QEMU's display, not which disks the
test attaches.

```bash
./compile kernel                         # kernel only, no root filesystem
./compile -j4                           # override default parallelism
./configure CONFIG_FILE=config.production.cfg
./compile CONFIG_FILE=config.production.cfg OPTFLAGS='-O0 -g0'
./compile BUILD_DIR=build-custom kernel  # separate build outputs
make test-build                         # configuration regression tests
make test                               # all available host regression tests
```

Pass the same `CONFIG_FILE` and `BUILD_DIR` to both scripts: configure does not
save command-line options. Configuration and compiler flag changes trigger
rebuilds automatically. `make clean` removes the selected build directory.

GitHub Actions builds a fresh kernel, switches to production configuration,
builds an ISO, and uploads artifacts. It does not publish releases or claim a
successful guest boot. `make test-boot` is an optional local QEMU smoke test;
its default milestone only confirms that loading the OpenRC executable began.

### Console LiveCD and disk installer

The Debian Trixie LiveCD is built as a console-only system. Before packing,
`tools/slim-live-rootfs.sh` purges desktop environments, X11/Wayland libraries,
graphical login managers, and non-console fonts, then verifies that the package
manager, locales, GRUB, filesystem tools, `dialog`, and the console font remain.
To include the change in an image, rebuild with `REBUILD_INITFS=1 make iso`.

Run `axon-install-tui` as root from the LiveCD. It offers English/Russian
installer text, a Debian system locale, an HTTP(S) Trixie mirror and optional
proxy, optional services/packages, and an optional desktop environment (the
default is console-only). APT indexes are refreshed from the selected mirror
before installation. Guided partitioning erases the selected whole disk;
custom partitioning assigns existing partitions and leaves unselected
partitions untouched. Linux system/data filesystems are ext2 and UEFI uses
FAT32. Custom mount assignments are limited to `/home`, `/var`, `/opt`, `/srv`,
and `/usr`; retained data partitions must already be ext2. The guided mode
creates only root plus an EFI system partition when booted in UEFI mode.

The installer displays the source and destination of every copied path. Review
its final summary carefully: it is a destructive disk installer, and guided
mode replaces the target disk's partition table.

Focused checks: `python3 tools/test-slim-live-rootfs.py`,
`python3 tools/test-axon-installer-tui.py`, and
`python3 tools/test-axon-installer-flow.py`. The installer flow test uses fake
devices in a disposable chroot; it is not a hardware or filesystem durability
test. Existing ISO/initfs files do not gain these changes until rebuilt.
