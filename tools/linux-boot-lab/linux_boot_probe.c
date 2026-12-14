/* Standalone BIOS protocol probe, not the AxonOS entry point. */
#include <stdint.h>
#include <bootmem.h>
#include "linux_bridge.h"

static struct bootmem map;
static struct bootmem mb2_map;
static uint8_t mb2[8192] __attribute__((aligned(8)));

static void out8(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0,%1" : : "a"(value), "Nd"(port));
}

static uint8_t in8(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1,%0" : "=a"(value) : "Nd"(port));
    return value;
}

static void print(const char *s)
{
    while (*s) {
        while (!(in8(0x3fd) & 0x20)) {}
        out8(0x3f8, *s++);
    }
}

static void hex(uint32_t v)
{
    const char *digits = "0123456789abcdef";
    for (int i = 28; i >= 0; i -= 4) {
        char s[2] = { digits[(v >> i) & 15], 0 };
        print(s);
    }
}

static uint32_t u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t checksum(const uint8_t *p, uint32_t size)
{
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < size; i++)
        hash = (hash ^ p[i]) * 16777619u;
    return hash;
}

void linux_boot_main(const uint8_t *p)
{
    out8(0x3f9, 0); out8(0x3fb, 0x80); out8(0x3f8, 1);
    out8(0x3f9, 0); out8(0x3fb, 3); out8(0x3fa, 0xc7);
    out8(0x3fc, 0x0b);
    uint32_t params_hash = checksum(p, 4096);
    print("LINUX_PROBE video="); hex(p[0x0f]); print(" mode="); hex(p[6]); print("\n");
    print("LINUX_PROBE params="); hex((uintptr_t)p);
    print(" loader="); hex(p[0x210]);
    print(" e820="); hex(p[0x1e8]);
    print(" cmd="); hex(u32(p + 0x228));
    print(" initrd="); hex(u32(p + 0x218));
    print(" size="); hex(u32(p + 0x21c));
    print("\n");
    int ok = bootmem_from_linux_e820(&map, p, 4096, 0x100000000ULL) == 0;
    print(ok ? "LINUX_PROBE E820_OK ranges=" : "LINUX_PROBE E820_FAIL ranges=");
    hex(map.count);
    print("\n");
    uint32_t cmd = u32(p + 0x228), rd = u32(p + 0x218);
    uint32_t size = u32(p + 0x21c);
    uint32_t cmd_len = 0, cmd_hash = 0;
    if (cmd) {
        const uint8_t *s = (const uint8_t *)(uintptr_t)cmd;
        while (cmd_len < 2048 && s[cmd_len]) cmd_len++;
        if (cmd_len < 2048) cmd_hash = checksum(s, cmd_len + 1);
    }
    uint32_t rd_hash = rd && size && size <= 512u * 1024 * 1024 &&
                       (uint64_t)rd + size <= 0x100000000ULL ?
                       checksum((const uint8_t *)(uintptr_t)rd, size) : 0;
    if (cmd) { print("LINUX_PROBE command="); print((const char *)(uintptr_t)cmd); print("\n"); }
    if (rd && u32(p + 0x21c) >= 8) {
        print("LINUX_PROBE initrd_first8=");
        const uint8_t *bytes = (const uint8_t *)(uintptr_t)rd;
        for (unsigned i = 0; i < 8; i++) {
            const char *digits = "0123456789abcdef";
            char s[3] = {digits[bytes[i] >> 4], digits[bytes[i] & 15], 0};
            print(s);
        }
        print("\n");
    }
    /* This is a reservation demonstration, not integration with the kernel's
     * allocator. Reject malformed/unsupported ranges rather than allocating. */
    uint64_t before = rd && size ? bootmem_free_bytes(&map, rd, (uint64_t)rd + size) : 0;
    if (!ok || !cmd || cmd_len == 2048 || !rd || !size || size > 512u * 1024 * 1024 ||
        (uint64_t)rd + size > 0x100000000ULL ||
        bootmem_reserve(&map, (uintptr_t)p, (uint64_t)(uintptr_t)p + 4096) ||
        bootmem_reserve(&map, cmd, (uint64_t)cmd + 2048) ||
        bootmem_reserve(&map, rd, (uint64_t)rd + size) ||
        bootmem_reserve(&map, 0x100000, 0x120000) ||
        bootmem_free_bytes(&map, rd, (uint64_t)rd + size) ||
        bootmem_free_bytes(&map, (uintptr_t)p, (uint64_t)(uintptr_t)p + 4096) ||
        !before || checksum(p, 4096) != params_hash ||
        checksum((const uint8_t *)(uintptr_t)rd, size) != rd_hash) {
        print("LINUX_PROBE RESERVE_FAIL\n");
    } else {
        print("LINUX_PROBE RESERVE_OK initrd_free_before=");
        hex((uint32_t)before);
        print(" initrd_free_after=00000000 params_free_after=00000000 unchanged=yes\n");
    }
    struct linux_bridge_locations loc = {
        (uint32_t)(uintptr_t)p, cmd, 0x100000, 0x120000, (uint32_t)(uintptr_t)mb2
    };
    int mb2_size = linux_bridge_build(p, (const char *)(uintptr_t)cmd, &loc,
                                      mb2, sizeof mb2);
    if (mb2_size > 0 &&
        !bootmem_from_multiboot(&mb2_map, 0x36d76289u, mb2, 0x100000000ULL) &&
        !bootmem_free_bytes(&mb2_map, rd, (uint64_t)rd + size) &&
        !bootmem_free_bytes(&mb2_map, (uintptr_t)p, (uint64_t)(uintptr_t)p + 4096) &&
        !bootmem_free_bytes(&mb2_map, cmd, (uint64_t)cmd + 1) &&
        !bootmem_free_bytes(&mb2_map, loc.bridge_start, loc.bridge_end) &&
        checksum(p, 4096) == params_hash &&
        checksum((const uint8_t *)(uintptr_t)cmd, cmd_len + 1) == cmd_hash &&
        checksum((const uint8_t *)(uintptr_t)rd, size) == rd_hash) {
        print("LINUX_BRIDGE MB2_OK bytes="); hex((uint32_t)mb2_size);
        print(" reservations=ok sources=unchanged\n");
    } else print("LINUX_BRIDGE MB2_FAIL\n");
    struct linux_bridge_range protected_ranges[] = {
        {loc.bridge_start, loc.bridge_end}, {rd, (uint64_t)rd + size}
    };
    struct linux_bridge_range bad_write = {loc.bridge_start, loc.bridge_start + 4096};
    if (linux_bridge_check_writes(p, &bad_write, 1, protected_ranges, 2) < 0) {
        bad_write.start = rd;
        bad_write.end = (uint64_t)rd + size;
        if (linux_bridge_check_writes(p, &bad_write, 1, protected_ranges, 2) < 0)
            print("LINUX_BRIDGE PREFLIGHT_OVERLAPS_REJECTED\n");
        else print("LINUX_BRIDGE PREFLIGHT_FAIL\n");
    } else print("LINUX_BRIDGE PREFLIGHT_FAIL\n");
    print("LINUX_BRIDGE HANDOFF_BLOCKED unverified_stub_writes\n");
    print("LINUX_PROBE DONE\n");
    for (;;) __asm__ volatile ("cli; hlt");
}
