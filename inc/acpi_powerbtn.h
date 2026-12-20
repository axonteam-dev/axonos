#pragma once

#include <stdint.h>

/*
 * Minimal ACPI Fixed-Feature power button handling:
 * - parses RSDP -> (X)SDT to locate FADT ("FACP")
 * - enables ACPI (SCI) if required
 * - installs SCI interrupt handler
 * - on PWRBTN_STS: clears status and requests graceful shutdown
 */
int acpi_powerbtn_init(uint64_t linux_boot_params_phys);

/* ACPI S5 soft-off via PM1_CNT (SLP_TYP + SLP_EN); falls back to shutdown_system() if no FADT PM1. */
void acpi_try_power_off(void);
