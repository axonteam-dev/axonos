#pragma once
#include <stdint.h>
/* Trust boundary: p and the low-memory map range are readable, identity-mapped,
 * and supplied by the specifically audited GRUB legacy x86_64 EFI loader.
 * This does not establish ExitBootServices independently. */
int efi_check_grub_legacy(const uint8_t *p);
