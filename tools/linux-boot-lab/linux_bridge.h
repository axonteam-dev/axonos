#pragma once
#include <stdint.h>
#include <stddef.h>

/* Validate the Linux x86 boot_params handed off by a Linux-protocol loader. */
int linux_bootparams_validate(const uint8_t *params, const char *cmdline);

struct linux_bridge_range {
    uint64_t start, end; /* half-open physical interval */
};
/* Pure preflight for a complete set of simultaneous write windows.
 * All writes must be disjoint usable RAM below 4GiB and must not overlap
 * any protected live interval. No writes are made, including to params.
 * Success is not permission to jump: completeness is the caller's burden. */
int linux_bridge_check_writes(const uint8_t *params,
                              const struct linux_bridge_range *writes,
                              size_t nwrites,
                              const struct linux_bridge_range *protected_ranges,
                              size_t nprotected);
