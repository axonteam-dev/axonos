# Disposable QEMU block-device probe

Run against a locally built Multiboot2 kernel:

```sh
python3 tools/server-block-lab/run.py --kernel /tmp/opencode/axonos-server-safety-build/axonos.elf
```

Requires a C compiler, `mksquashfs`, `grub-mkrescue`, and QEMU. The script
builds a private minimal initfs and ISO and creates fresh temporary raw disks
under `/tmp/opencode`. It never attaches an existing disk. The guest fixture
reads and writes the scratch disk, including unaligned and 128 KiB transfers,
and requests a block-device cache flush. It also checks `fsync` and `fdatasync`
on the RAM-backed live root. The host checks the resulting raw disk bytes after
QEMU exits; this does not prove power-loss durability.

The default cases are IDE, AHCI, NVMe and PVSCSI under QEMU TCG. IDE uses one
vCPU; the others use two configured vCPUs. Use `--controller` to select
individual cases. Configured vCPUs do not imply SMP was enabled in the tested
kernel. This is a short functional
test, not a power-loss, concurrent-I/O, migration, VMware or durability test.
