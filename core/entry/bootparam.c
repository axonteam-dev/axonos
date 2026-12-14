#include <bootparam.h>
#include <stdint.h>
#include <stddef.h>

static uint32_t bootparam_read32(const uint8_t *p) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int linux_bootparams_ramdisk(const void *boot_params, uintptr_t *start_out, size_t *size_out) {
        const uint8_t *p = (const uint8_t *)boot_params;
        if (!p || !start_out || !size_out)
                return -1;

        uint32_t hdr_magic = bootparam_read32(p + LINUX_BOOTPARAM_OFF_HDR_MAGIC);
        if (hdr_magic != LINUX_BOOTPARAM_HEADER_MAGIC)
                return -2;

        uint32_t img_lo = bootparam_read32(p + LINUX_BOOTPARAM_OFF_RAMDISK_IMG);
        uint32_t img_hi = bootparam_read32(p + LINUX_BOOTPARAM_OFF_EXT_RD_IMG);
        uint32_t sz_lo = bootparam_read32(p + LINUX_BOOTPARAM_OFF_RAMDISK_SZ);
        uint32_t sz_hi = bootparam_read32(p + LINUX_BOOTPARAM_OFF_EXT_RD_SZ);

        uint64_t img = ((uint64_t)img_hi << 32) | (uint64_t)img_lo;
        uint64_t sz64 = ((uint64_t)sz_hi << 32) | (uint64_t)sz_lo;

        if (sz64 == 0)
                return -3;
        if (sz64 != (uint64_t)(size_t)sz64)
                return -4;
        /* The caller must be able to reserve the entire half-open interval. */
        uint64_t addr_max = (uint64_t)~(uintptr_t)0;
        if (img > addr_max || sz64 > addr_max - img)
                return -4;

        *start_out = (uintptr_t)img;
        *size_out = (size_t)sz64;
        return 0;
}
