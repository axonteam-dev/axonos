# Shared anonymous mmap lab

Run `python3 tools/shared-anon-lab/run.py --timeout 120 --log /tmp/opencode/shared-anon-serial.log`.
It uses `build/axonos.sfs` and the existing `build/axon` (override with
`--kernel`), gcc, `unsquashfs`, `mksquashfs`, `grub-mkrescue`, and QEMU. The
runner extracts a private root filesystem, replaces its systemd executable
with the static `-nostdlib` probe, then repacks it as a temporary ISO. This
ensures QEMU actually runs the probe rather than the original init. The VM is
networkless and diskless; `--cpus N` selects 1..16 TCG vCPUs.

The init reports each operation before performing it. It verifies all bytes of
an untouched shared anonymous page, writes and reads it, creates a second
mapping, checks zero-fill and independence, unmaps the first, and checks a
fresh mapping and the survivor. It prints mapping addresses and whether they
are adjacent; the OS is not required to place independent mappings adjacent
or reuse the same address. No fork/interprocess sharing is tested. A timeout
after a `begin` marker indicates lack of progress, not by itself a specific
page fault or corruption diagnosis. `--log` retains the full boot/serial log.
`--screenshot PATH.png` periodically saves the guest display; this requires
`ffmpeg` to convert QEMU's PPM monitor capture to PNG. Screenshots show the
probe VM only, not the normal desktop or VMware.
