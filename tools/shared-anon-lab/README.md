# Shared anonymous mmap lab

Run `python3 tools/shared-anon-lab/run.py --timeout 120 --log /tmp/opencode/shared-anon-serial.log`.
It uses the existing `build/axonos.elf` (override with `--kernel`), gcc,
`mksquashfs`, `grub-mkrescue`, and QEMU. It builds a private temporary ISO
and tiny SquashFS with a static `-nostdlib` init, not systemd; the path and
kernel option merely select that init. One networkless, diskless, single-vCPU
TCG VM is started and terminated on PASS, FAIL, exit, or timeout.

The init reports each operation before performing it. It verifies all bytes of
an untouched shared anonymous page, writes and reads it, creates a second
mapping, checks zero-fill and independence, unmaps the first, and checks a
fresh mapping and the survivor. It prints mapping addresses and whether they
are adjacent; the OS is not required to place independent mappings adjacent
or reuse the same address. No fork/interprocess sharing is tested. A timeout
after a `begin` marker indicates lack of progress, not by itself a specific
page fault or corruption diagnosis. `--log` retains the full boot/serial log.
