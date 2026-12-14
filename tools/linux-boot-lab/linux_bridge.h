#pragma once
#include <stdint.h>
#include <stddef.h>

/* Addresses describe the actual physical locations, including the entire live
 * Linux-protocol probe image. The caller owns and bounds all readable inputs.
 * This only prepares tags; it does not authorize or perform a kernel jump. */
struct linux_bridge_locations {
    uint32_t params, cmdline, bridge_start, bridge_end, output;
};
int linux_bridge_build(const uint8_t *params, const char *cmdline,
                       const struct linux_bridge_locations *loc,
                       uint8_t *output, size_t capacity);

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
