#ifndef SMP_MADT_H
#define SMP_MADT_H

#include <stdint.h>
#include <smp.h>

/* Use the ACPI RSDP physical pointer from Linux boot_params, then BIOS scan. */
int smp_madt_enumerate(uint8_t bsp_apic, int *out_n, uint8_t out_map[SMP_MAX_CPUS],
		       uint64_t linux_boot_params_phys);

#endif
