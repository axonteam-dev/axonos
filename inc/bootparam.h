/* bootparam.h — subset of Linux x86 boot protocol (zeropage) for initrd */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* setup_header.header ("HdrS") at boot_params + 0x202 */
#define LINUX_BOOTPARAM_HEADER_MAGIC 0x53726448u

/* ramdisk_image / ramdisk_size live in setup_header (boot_params + 0x218 / 0x21c).
 * High halves are in boot_params.ext_ramdisk_* (NOT in setup_header), per Linux uapi. */
#define LINUX_BOOTPARAM_OFF_HDR_MAGIC   0x202u
#define LINUX_BOOTPARAM_OFF_RAMDISK_IMG 0x218u
#define LINUX_BOOTPARAM_OFF_RAMDISK_SZ  0x21cu
#define LINUX_BOOTPARAM_OFF_EXT_RD_IMG  0x0c0u
#define LINUX_BOOTPARAM_OFF_EXT_RD_SZ   0x0c4u
#define LINUX_BOOTPARAM_OFF_ACPI_RSDP   0x070u
#define LINUX_BOOTPARAM_OFF_CMDLINE     0x228u
#define LINUX_BOOTPARAM_OFF_EXT_CMDLINE 0x0c8u

/* Size of the Linux x86 boot_params zeropage. */
#define LINUX_BOOTPARAM_MIN_SIZE 4096u

/* Maximum supported initrd size. */
#define AXON_INITRD_SIZE_MAX ((uint64_t)(2048u * 1024u * 1024u))

/* Return the physical initrd start and size if HdrS is present and size != 0. */
int linux_bootparams_ramdisk(const void *boot_params, uintptr_t *start_out, size_t *size_out);
