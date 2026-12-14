# Direct autofs v5 guest fixture

This is a small, deliberately invoked end-to-end test of the Linux 6.6
**direct** autofs userspace ABI used by systemd. It is not a systemd
integration test or an expiry test.

The direct-v5 fixture has passed on AxonOS in diskless BIOS/QEMU and
non-Secure-Boot OVMF/QEMU (2 CPUs, 2 GiB), including READY after covering
tmpfs, FAIL returning ENODEV, and cleanup. The module-registration build
(`AUTOFS_FS=m`) has also passed the BIOS fixture after boot-loading the
AxonOS-profile `autofs4.ko`. These are short protocol tests, not evidence
of full systemd boot, expiry, general Linux module ABI, or SMP stability.

## Safety and prerequisites

Run only as root in a **disposable, isolated guest**, never on the host or a
valuable system. The opt-in argument is an acknowledgement, not a VM
detector. The program creates a new mount namespace, makes its mounts private,
and refuses to proceed unless `/run` is tmpfs or ramfs. It creates its own
unpredictable directory under `/run`; it accepts no mountpoint argument.
It does not open disk devices or access test files on disk. For a genuinely
diskless run, boot a memory-only initramfs with no disks attached and no swap;
tmpfs can otherwise be backed by swap. Provide console access and a way to
reboot or destroy the guest if the kernel hangs. Do not use a shared or
persistent guest.

The guest needs Linux-compatible mount namespaces and `CAP_SYS_ADMIN`, autofs
and tmpfs enabled, a mounted `/run` tmpfs or ramfs, and `/dev/autofs`. On
Linux, devtmpfs normally supplies the device when autofs is available; if
necessary in a private guest `/dev`, `mknod /dev/autofs c 10 235` creates
the conventional Linux misc device node. The kernel must also support
`pipe2`, `fork`, `setpgid`, `poll`, and the `/dev/autofs` ioctl interface.
Restricted containers often lack the required namespace/mount capabilities;
they are not a substitute for the disposable guest.

## Compile without running

From the repository root on a Linux development host with GNU libc and Linux
UAPI headers installed:

```sh
mkdir -p /tmp/opencode
cc -std=gnu11 -O2 -Wall -Wextra -Werror \
  tools/autofs-test/autofs-guest.c -o /tmp/opencode/autofs-guest
```

This command only compiles; it performs no mounts. It uses the installed Linux
UAPI headers, not AxonOS internal headers. For a guest with a different CPU or
libc, use the appropriate Linux cross-compiler and sysroot. A static build
(`-static`, with static libc installed) is convenient for an initramfs;
otherwise include its dynamic loader and libraries in the image.

## Run manually in a diskless guest

1. Put the guest-compatible executable into a **memory-only initramfs** at
   build time. Boot the guest with no disk devices, no swap, and an interactive
   root shell. This fixture does not build an image or launch QEMU.
2. Ensure `/dev` contains the kernel's autofs device and `/run` is already a
   tmpfs or ramfs. For example, in a disposable initramfs shell with the
   necessary directories and mount utility available, mount devtmpfs on
   `/dev` and tmpfs on `/run`. Ensure autofs is built in or the guest has
   loaded its module. Do not run these setup operations on the host.
3. In the guest, run:

   ```sh
   /path/to/autofs-guest --i-am-in-a-disposable-guest
   ```

4. Capture the console log and exit status. Success ends with
   `PASS: direct v5 READY and FAIL; mounts removed` and status 0. Status 1
   means a test or cleanup failure; status 2 means the explicit opt-in was
   missing. A timeout or hung guest is a failure to investigate, not a pass.
   Destroy the guest afterwards, particularly if cleanup reported errors.

## What is checked

The daemon opens `/dev/autofs`, calls VERSION, creates a close-on-exec pipe
with a nonblocking read end, and mounts autofs with
`fd=...,pgrp=...,minproto=5,maxproto=5,direct`, as systemd does. It obtains
the mount device from `stat`, encodes it in Linux's `new_encode_dev` form,
and issues OPENMOUNT with the absolute path and appended NUL. PROTOVER must
return 5; PROTOSUBVER is printed. TIMEOUT is set to 30 seconds and checked
using the next TIMEOUT call's returned *previous* value.

Each forked client switches to a different process group before `stat` on
`trigger/.`; otherwise the daemon process group bypasses the trigger. The
parent reads a full UAPI v5 packet and checks the protocol, direct-missing
type, token, bounded name, and requester PID. It verifies the client has not
returned before responding. For READY, it covers the direct trigger with
tmpfs, responds using the token, and expects the lookup to succeed; it then
unmounts the covering tmpfs. A second request receives FAIL with negative
`ENODEV`, and the client must observe `ENODEV`. Finally the fixture makes
autofs catatonic, closes its control fd, unmounts it, and removes the
directories. On errors cleanup is best effort, including lazy detach; a
failed normal autofs unmount still fails the test. Poll waits are bounded,
but a defective kernel can still hang in a syscall, so external guest recovery
is required.

ABI references: Linux v6.6 `include/uapi/linux/auto_fs.h`,
`include/uapi/linux/auto_dev-ioctl.h`, `fs/autofs/dev-ioctl.c`, and systemd
v255 `src/core/automount.c`. The headers determine native packet layout;
the fixture does not hard-code a 32/64-bit packet size. Linux FAIL expects a
negative errno; a nonnegative status is translated to `-ENOENT`.

For a reference run on a Linux kernel image with built-in autofs and devtmpfs:

```sh
python3 tools/autofs-test/test-reference-linux.py --kernel /path/to/vmlinuz
```

This creates a temporary memory-only initramfs and launches QEMU without
network or disks. It requires a statically linked C library, `cpio`, and QEMU.
It tests the fixture against Linux, not the AxonOS implementation.

## AxonOS protocol core module

`bash tools/autofs-test/build-core-module.sh build/modules/axonos_autofs_core.ko`
builds a separate AxonOS-profile ELF module containing the protocol packet,
request, mount-option and ioctl-validation code. Its init function runs a
packet self-test and logs that it does **not** register an autofs filesystem.
It deliberately is not named `autofs4.ko`, cannot service `.automount` units,
and does not suppress the systemd warning. It is not a generic Linux module.

`make autofs4-module` builds `build/modules/autofs4.ko`. Its init calls
the native registration API and propagates registration failures. It is an
AxonOS-specific registration module, not the upstream Linux autofs binary;
the protocol/VFS engine remains kernel-resident. Module unload is disabled.

The native direct-v5 path includes VFS requests and mount rewalk, VERSION,
OPENMOUNT (exact canonical paths), CLOSEMOUNT, PROTOVER, PROTOSUBVER, READY,
FAIL, CATATONIC and the TIMEOUT policy exchange. TIMEOUT does not arm a
kernel timer: as in Linux, expiration requires a separate daemon operation.
EXPIRE, reconnection, indirect mounts and offset mounts are not supported;
their commands fail rather than manufacture success.

`/sys/class/misc/autofs` is published only after both filesystem and control
device registration succeed. This removes systemd's early missing-module
warning for a registered native implementation; it does not prove `.automount`
unit integration or complete boot.

## Reproducible AxonOS guest test

Build an audited Linux-protocol image, then use a **new** output directory:

```sh
make BUILD_DIR=/tmp/opencode/autofs-build CONFIG_FILE=config.cfg -j8 kernel
python3 tools/linux-boot-lab/build-image.py \
  --build-dir /tmp/opencode/autofs-build /tmp/opencode/autofs-axon
python3 tools/autofs-test/test-axon.py \
  --image /tmp/opencode/autofs-axon --source-iso build/axonos.iso \
  --module /tmp/opencode/autofs-build/modules/autofs4.ko \
  --output-dir /tmp/opencode/autofs-guest-run
```

The source ISO and production initfs are never changed. The private root,
test ISO and logs are retained. The runner uses `-cpu max`: host glibc's
startup objects may require x86-64-v3. A silent program with QEMU's default
CPU is not a successful test.

For module mode supply the matching module with `--module /path/to/autofs4.ko`.
For OVMF supply both `--ovmf-code` and `--ovmf-vars`; only the private copy of
the variable template is written. Secure Boot is not tested by this runner.

## Current ISO checkpoint

`build/axonos.iso` was rebuilt with the module-mode registration path and
one GRUB `linux` + `initrd` entry. SHA-256:
`6fb184b71a96a9cb34486e3faf9847ea6a28bafd0ae2fff4ab30cbf572b43d90`.
The previous image is retained as `build/axonos.iso.pre-autofs-20261211`.
It is a short-boot-tested, uncommitted development image, not a stability,
Secure Boot, physical-hardware or complete userspace boot certification.
