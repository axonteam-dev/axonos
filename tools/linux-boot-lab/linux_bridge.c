/* Fail-closed validation of Linux x86 boot_params before the kernel handoff. */
#include "linux_bridge.h"
#include <bootmem.h>
#include "efi_check.h"

static uint16_t r16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static uint32_t r32(const uint8_t *p)
{
    return (uint32_t)r16(p) | (uint32_t)r16(p + 2) << 16;
}
static uint64_t r64(const uint8_t *p)
{
    return (uint64_t)r32(p) | (uint64_t)r32(p + 4) << 32;
}

int linux_bootparams_validate(const uint8_t *p, const char *cmdline)
{
    struct bootmem map;
    uint32_t cmd, rd, size;
    uint64_t cmd_end, rd_end, fb = 0, fb_end = 0;
    size_t cmd_len = 0;
    int efi;

    if (!p || !cmdline || r32(p + 0x202) != 0x53726448u ||
        r64(p + 0x250) || r32(p + 0xc0) || r32(p + 0xc4) ||
        r32(p + 0xc8))
        return -1;
    efi = r32(p + 0x1c0) != 0;
    if (efi) {
        int status = efi_check_grub_legacy(p);
        if (status)
            return -100 + status;
    }
    if (bootmem_from_linux_e820(&map, p, 4096, 0x100000000ULL))
        return -2;

    cmd = r32(p + 0x228);
    rd = r32(p + 0x218);
    size = r32(p + 0x21c);
    while (cmd_len < 2048 && cmdline[cmd_len])
        cmd_len++;
    if (cmd_len == 2048 || !cmd || !rd || !size ||
        size > 2u * 1024u * 1024u * 1024u)
        return -3;
    cmd_end = (uint64_t)cmd + cmd_len + 1;
    rd_end = (uint64_t)rd + size;
    if (cmd_end > 0x100000000ULL || rd_end > 0x100000000ULL ||
        !bootmem_is_free(&map, rd, rd_end))
        return -4;
    if (p[0x0f] == 0x23 || p[0x0f] == 0x70) {
        uint32_t width = r16(p + 0x12);
        uint32_t height = r16(p + 0x14);
        uint32_t bpp = r16(p + 0x16);
        uint32_t pitch = r16(p + 0x24);
        fb = r32(p + 0x18);
        if (r32(p + 0x36) & 2u)
            fb |= (uint64_t)r32(p + 0x3a) << 32;
        if (!fb || !width || !height || !pitch ||
            (bpp != 24 && bpp != 32) || pitch < width * (bpp / 8))
            return -5;
        fb_end = fb + (uint64_t)pitch * height;
        if (p[0x0f] == 0x70 && r32(p + 0x1c))
            fb_end = fb + r32(p + 0x1c);
        if (fb_end <= fb || fb_end > 0x100000000ULL)
            return -5;
        if (p[0x0f] == 0x70 &&
            (!p[0x26] || !p[0x28] || !p[0x2a] ||
             p[0x26] > 8 || p[0x28] > 8 || p[0x2a] > 8 ||
             p[0x27] + p[0x26] > bpp ||
             p[0x29] + p[0x28] > bpp ||
             p[0x2b] + p[0x2a] > bpp))
            return -5;
        if (p[0x0f] == 0x70) {
            uint64_t red = ((1ULL << p[0x26]) - 1) << p[0x27];
            uint64_t green = ((1ULL << p[0x28]) - 1) << p[0x29];
            uint64_t blue = ((1ULL << p[0x2a]) - 1) << p[0x2b];
            if ((red & green) || (red & blue) || (green & blue))
                return -5;
        }
    } else if (p[0x0f] > 1) {
        return -5;
    }
    if ((fb_end && (rd < fb_end && fb < rd_end)) ||
        (cmd < rd_end && rd < cmd_end))
        return -6;
    return 0;
}

static int overlap(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    return a < d && c < b;
}

int linux_bridge_check_writes(const uint8_t *p,
                              const struct linux_bridge_range *writes,
                              size_t nwrites,
                              const struct linux_bridge_range *protected_ranges,
                              size_t nprotected)
{
    struct bootmem map;
    if (!p || !writes || !nwrites || nwrites > 64 || nprotected > 64 ||
        (nprotected && !protected_ranges) ||
        bootmem_from_linux_e820(&map, p, 4096, 0x100000000ULL))
        return -1;
    for (size_t i = 0; i < nprotected; i++)
        if (protected_ranges[i].start >= protected_ranges[i].end)
            return -1;
    for (size_t i = 0; i < nwrites; i++) {
        uint64_t a = writes[i].start, b = writes[i].end;
        if (a >= b || b > 0x100000000ULL || !bootmem_is_free(&map, a, b))
            return -1;
        for (size_t j = 0; j < nprotected; j++)
            if (overlap(a, b, protected_ranges[j].start, protected_ranges[j].end))
                return -1;
        for (size_t j = 0; j < i; j++)
            if (overlap(a, b, writes[j].start, writes[j].end))
                return -1;
    }
    return 0;
}
