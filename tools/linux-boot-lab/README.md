# Linux-to-Multiboot2 bridge

The standard `build/axonos.iso` now boots only through GRUB `linux` +
`initrd`; the Multiboot menu entry is gone. `tools/build-glibc-iso.sh`
builds `/boot/axon` with `build-image.py` and packages it with
`/boot/initfs.sfs`. The bridge still converts Linux `boot_params` into an
internal Multiboot2 handoff for the audited stub.

## Standalone image builder

From the repository root, build to a **new** path in an existing directory:

```sh
python3 tools/linux-boot-lab/build-image.py /path/to/linux-image
```

The image is built from `build/axonos.elf` and
`build/axonos.payload.elf`, without an initfs or ISO. The builder performs
the same audited object/script and bootmem-source hash checks, relink byte
comparison, embedded payload decompression comparison, and ELF range checks
as the current-build runner below. It does not weaken or remove the runtime
guards. A temporary directory on the destination filesystem is used and the
finished image is published atomically without replacing any existing path.
It requires Python 3, gcc with 32-bit freestanding support, ld, nasm, objcopy,
nm and lz4. The toolchain and current audited inputs must be compatible.

For a separate diskless BIOS QEMU test with the real initfs, choose a **new**
output directory:

```sh
python3 tools/linux-boot-lab/test-image.py /path/to/linux-image build/axonos.sfs /path/to/new-test-dir
```

The test requires grub-mkrescue, xorriso and qemu-system-x86_64. It saves a
private ISO, serial, register dump and VGA screenshot; inspect those artifacts
to establish boot progress. It does not assert systemd or completed boot.
The image uses the 32-bit x86 Linux boot protocol. It has been tested with
GRUB on BIOS and with the GRUB x86_64 EFI legacy loader in OVMF; that is not a
general firmware, Secure Boot, or real-hardware guarantee. GRUB uses `linux`
and `initrd`, but the audited stub still receives a Multiboot2-compatible
handoff internally.

## Current build runner

Run `python3 tools/linux-boot-lab/run-current.py` from the repository root.
It consumes `build/axonos.elf`, `build/axonos.payload.elf`, and the real
`build/axonos.sfs`; it does not rebuild or modify the normal ISO or kernel.
It requires the audited bootstrap object and linker script hashes and the
existing bootmem source/header hashes, relinks the bootstrap with the same
link command and object order as the makefile, and compares the ELF byte for
byte. It locates the embedded LZ4 via ELF symbols and file-backed PT_LOAD,
then compares its decompression to the current payload. ELF load ranges,
including BSS, and the stub stack and `_end` are derived from the current ELF.
Any mismatch aborts. The audited stub still uses Multiboot2 internally; GRUB
loads the private bridge using `linux` and `initrd`, not `multiboot`.

The runner retains its uniquely named private ISO and intermediate files under
`/tmp/opencode/linux-current-*`, prints their path, and runs diskless BIOS QEMU:
first a 512 MiB negative check, then 2 GiB with systemd as init. Success means
the logged systemd PID 1 executed and forked, not that the system finished
booting. The runner itself is a BIOS test; OVMF coverage is documented at the
end of this file. Like the snapshot runner below, it only covers the audited
early boot behavior and is not a general safety proof.

The automated success markers require `QEMU_LOG_ENABLE` in the **current**
payload. Without it, an `INCOMPLETE` result from missing serial markers does
not mean the kernel hung; inspect the guest VGA display instead. For the
current non-debug build, a separate 2 GiB BIOS QEMU run of the generated ISO
showed systemd units and `Started systemd-journald.service` on VGA. This is
not evidence that the entire boot completed.

Run `python3 tools/test-linux-boot.py` from the repository root. It builds a
standalone Linux x86 boot-protocol image and private GRUB ISOs under
`/tmp/opencode`, then runs QEMU without user disks. If `build/axonos.sfs` is
present, the test copies it into a private ISO and supplies it with GRUB
`initrd /boot/initfs.sfs`. Otherwise that case is explicitly skipped. A large
ISO needs sufficient free temporary storage.

`linux_bridge_build` is **only a tag-construction experiment**. It emits a
command-line tag, an `initfs` module tag, E820 memory-map entries, a framebuffer
tag, and an end tag. It validates before touching its output: malformed E820,
overflow, unsupported setup_data, EFI handoff, high pointers, unsupported
video, colour-mask conflicts, insufficient capacity, or conflicting source
ranges cause failure. It overlays reservations for the original boot_params,
command line, and the entire live probe; Multiboot module and framebuffer tags
represent their own reservations. The QEMU test runs the repository's MB2
memory parser over the result and verifies reservations and pre/post checksums
of the real inputs. Checksums are diagnostic, not a proof against collisions.

The caller must supply correct physical locations and readable input buffers.
The image enters and initializes a stack/BSS according to the Linux boot
protocol **before** the C-level E820 checks; it is not hardened against a
malicious or broken bootloader. The bridge does not implement a native EFI
handoff or call `ExitBootServices`; it accepts GRUB EFI legacy `boot_params`
only after structural validation. It rejects `setup_data`, high
initrd/cmdline pointers, palette graphics, and arbitrary screen modes. A
BIOS loader may describe a linear framebuffer with video type 0x70; that
value alone does not imply an EFI handoff.

The original probe deliberately ends with `HANDOFF_BLOCKED`. The separate
`python3 tools/linux-boot-lab/run-kernel.py` experiment attempts a real
handoff with **one SHA-256-pinned binary snapshot**, not arbitrary builds. It
refuses changed stub, payload and bootmem inputs. It independently decompresses
the embedded LZ4 and checks it equals the matching safe-initrd-lab payload.
The unrelated `build/axonos.payload.elf` need not match and is not substituted.
The runner creates a private ISO containing the real `build/axonos.sfs`.
It first checks that a low-memory QEMU instance is stopped before handoff, and
then tries BIOS QEMU with 2 GiB; neither VM has a user disk. It requires initfs,
`/proc/cmdline` access and a kernel trace of PID 1 named systemd forking.
That confirms execution beyond the init attempt, not a completed system boot.

The snapshot's stub is ELF-loaded only after checks against the real E820 and
live bridge, boot_params, command line, initrd and framebuffer. The checks
include its entire PT_LOAD memory, full 16 MiB decompression window, and
payload PT_LOADs including the low mailbox. Its stack, page tables and MB2
copy are within the stub PT_LOAD/BSS. Before jumping, the runner reproduces
the pinned stub's guarded bootmem parking decision, and its MB2 map reserves
the loader's live objects. The bridge occupies the kernel's low load range:
that overlap is allowed *only in the later phase*, after jumping to the stub,
whose pinned implementation copies MB2 into its own BSS before loading the
kernel. The trampoline enters the stub in 32-bit mode using the Multiboot2
register ABI; the stub itself establishes long mode.

This is an experiment, not a general bootloader or a proof of safety for
arbitrary firmware, kernel code or layouts. Early bridge initialization relies
on GRUB honoring the Linux protocol; the preflight cannot establish all future
kernel allocations or writes. It only covers the audited early windows and
the pinned stub's parking policy. Review and update the guards before using
a rebuilt stub, a changed bootmem implementation, another payload, or another
platform.

On EFI input the bridge requires GRUB's `EL64` metadata, loader ID, a
structurally valid EFI memory map and system table, and reserves firmware,
runtime, GOP and map buffers. It does **not** implement `ExitBootServices` or
EFI runtime services; successful EBS by the chosen GRUB path remains a
provenance assumption, not something `boot_params` proves. Secure Boot, real
ThinkPad T490 firmware, full GOP/PCI aperture ownership, ACPI runtime use and
RAM above 4 GiB are not established. The final ISO was verified disklessly in
BIOS/QEMU and OVMF at 2 GiB/2 CPU to `Welcome to AxonOS 4.1.0!`, but that is
not a full-boot, stability, or hardware compatibility proof.

`linux_bridge_check_writes` is a separate, read-only preflight primitive. It
rejects write windows that overlap each other, any caller-provided live
objects, holes or non-usable entries in E820, and windows outside the 4 GiB
identity map. It does not determine the write windows or relocation policy,
does not simulate changing lifetimes between phases, and does not inspect or
modify `boot/kzip_stub.c`. Its successful return is insufficient for handoff:
the caller must first prove the list complete for the exact stub version,
including its dynamic destinations, stack, BSS, low mailbox and ELF segments.
