#include <bootmem.h>
#include <paging.h>


static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read64(const uint8_t *p)
{
    return (uint64_t)read32(p) | ((uint64_t)read32(p + 4) << 32);
}

/* Insert usable RAM, merging overlapping or adjacent entries. */
static int add_usable(struct bootmem *map, uint64_t start, uint64_t end)
{
    size_t i, j;
    if (start >= map->limit || end <= start)
        return 0;
    if (end > map->limit)
        end = map->limit;
    start = (start + PAGE_SIZE_4K - 1u) & ~(PAGE_SIZE_4K - 1u);
    end &= ~(PAGE_SIZE_4K - 1u);
    if (start >= end)
        return 0;
    for (i = 0; i < map->count && map->ranges[i].end < start; i++) {}
    j = i;
    while (j < map->count && map->ranges[j].start <= end) {
        if (map->ranges[j].start < start) start = map->ranges[j].start;
        if (map->ranges[j].end > end) end = map->ranges[j].end;
        j++;
    }
    if (i == j) {
        if (map->count == BOOTMEM_MAX_RANGES) return -1;
        for (size_t k = map->count; k > i; k--)
            map->ranges[k] = map->ranges[k - 1];
        map->count++;
    } else {
        size_t removed = j - i - 1;
        for (size_t k = i + 1; k + removed < map->count; k++)
            map->ranges[k] = map->ranges[k + removed];
        map->count -= removed;
    }
    map->ranges[i].start = start;
    map->ranges[i].end = end;
    return 0;
}

int bootmem_from_linux_e820(struct bootmem *map, const void *params,
                            size_t params_size, uint64_t limit)
{
    const uint8_t *p = (const uint8_t *)params;
    const size_t table = 0x2d0, stride = 20;
    unsigned count;

    if (!map || !p || params_size < 4096 || !limit ||
        (limit & (PAGE_SIZE_4K - 1u)) || limit > UINT64_MAX - PAGE_SIZE_4K)
        return -1;
    /* The linked setup_data list may extend or change the memory map. */
    if (read64(p + 0x250) != 0) return -1;
    count = p[0x1e8];
    if (!count || count > 128) return -1;
    map->count = 0;
    map->limit = limit;
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *e = p + table + i * stride;
        uint64_t base = read64(e), len = read64(e + 8);
        if (len > UINT64_MAX - base) return -1;
        if (read32(e + 16) == 1 && add_usable(map, base, base + len) != 0)
            return -1;
    }
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *e = p + table + i * stride;
        uint64_t base = read64(e), len = read64(e + 8);
        if (read32(e + 16) != 1 && bootmem_reserve(map, base, base + len) != 0)
            return -1;
    }
    return map->count ? 0 : -1;
}

int bootmem_from_linux_bootparams(struct bootmem *map, const void *params,
                                  size_t params_size, uint64_t limit)
{
    const uint8_t *p = (const uint8_t *)params;
    uint64_t cmd, rd, rd_size, fb, fb_size;
    size_t cmd_len = 0;
    if (!p || params_size < 4096 ||
        read32(p + 0x202) != 0x53726448u ||
        read64(p + 0x250) || read32(p + 0xc8))
        return -1;
    if (bootmem_from_linux_e820(map, p, params_size, limit) != 0)
        return -1;

    uintptr_t params_pa = (uintptr_t)p;
    if (bootmem_reserve(map, params_pa, (uint64_t)params_pa + 4096) != 0)
        return -1;

    cmd = read32(p + 0x228);
    if (!cmd || cmd > UINT64_MAX - 2048)
        return -1;
    const char *line = (const char *)(uintptr_t)cmd;
    while (cmd_len < 2048 && line[cmd_len])
        cmd_len++;
    if (cmd_len == 2048 ||
        bootmem_reserve(map, cmd, cmd + cmd_len + 1) != 0)
        return -1;

    rd = (uint64_t)read32(p + 0x218) | ((uint64_t)read32(p + 0xc0) << 32);
    rd_size = (uint64_t)read32(p + 0x21c) | ((uint64_t)read32(p + 0xc4) << 32);
    if (rd_size) {
        if (!rd || rd_size > 2ULL * 1024 * 1024 * 1024 ||
            rd_size > UINT64_MAX - rd ||
            bootmem_reserve(map, rd, rd + rd_size) != 0)
            return -1;
    }

    uint32_t efi_map = read32(p + 0x1d0);
    uint32_t efi_map_size = read32(p + 0x1d4);
    if (efi_map_size &&
        (!efi_map || bootmem_reserve(map, efi_map,
                                     (uint64_t)efi_map + efi_map_size) != 0))
        return -1;

    if (p[0x0f] == 0x23 || p[0x0f] == 0x70) {
        fb = read32(p + 0x18);
        if (read32(p + 0x36) & 2u)
            fb |= (uint64_t)read32(p + 0x3a) << 32;
        fb_size = p[0x0f] == 0x70 && read32(p + 0x1c)
                ? read32(p + 0x1c)
                : (uint64_t)(p[0x24] | (uint16_t)p[0x25] << 8) *
                  (p[0x14] | (uint16_t)p[0x15] << 8);
        if (!fb || !fb_size || fb_size > UINT64_MAX - fb ||
            bootmem_reserve(map, fb, fb + fb_size) != 0)
            return -1;
    }
    if (bootmem_reserve(map, 0xb8000, 0xb9000) != 0)
        return -1;
    return 0;
}

int bootmem_reserve(struct bootmem *map, uint64_t start, uint64_t end)
{
    if (!map || end < start) return -1;
    if (end == start || start >= map->limit) return 0;
    if (end > map->limit) end = map->limit;
    start &= ~(PAGE_SIZE_4K - 1u);
    end = (end + PAGE_SIZE_4K - 1u) & ~(PAGE_SIZE_4K - 1u);
    for (size_t i = 0; i < map->count;) {
        struct bootmem_range *r = &map->ranges[i];
        if (r->end <= start || r->start >= end) {
            i++;
        } else if (start <= r->start && end >= r->end) {
            for (size_t j = i + 1; j < map->count; j++)
                map->ranges[j - 1] = map->ranges[j];
            map->count--;
        } else if (start <= r->start) {
            r->start = end;
            i++;
        } else if (end >= r->end) {
            r->end = start;
            i++;
        } else {
            if (map->count == BOOTMEM_MAX_RANGES) return -1;
            for (size_t j = map->count; j > i + 1; j--)
                map->ranges[j] = map->ranges[j - 1];
            map->ranges[i + 1].start = end;
            map->ranges[i + 1].end = r->end;
            r->end = start;
            map->count++;
            break;
        }
    }
    return 0;
}

int bootmem_is_free(const struct bootmem *map, uint64_t start, uint64_t end)
{
    if (!map || end <= start) return 0;
    for (size_t i = 0; i < map->count; i++)
        if (start >= map->ranges[i].start && end <= map->ranges[i].end)
            return 1;
    return 0;
}

uint64_t bootmem_free_bytes(const struct bootmem *map, uint64_t start, uint64_t end)
{
    uint64_t total = 0;
    if (!map || end <= start) return 0;
    for (size_t i = 0; i < map->count; i++) {
        uint64_t lo = map->ranges[i].start > start ? map->ranges[i].start : start;
        uint64_t hi = map->ranges[i].end < end ? map->ranges[i].end : end;
        if (hi > lo) total += hi - lo;
    }
    return total;
}

int bootmem_find_topdown(const struct bootmem *map, uint64_t size,
                         uint64_t alignment, uint64_t floor, uint64_t ceiling,
                         uint64_t guard, uint64_t *start)
{
    if (!map || !start || !size || !alignment ||
        (alignment & (alignment - 1u))) return -1;
    if (ceiling > map->limit) ceiling = map->limit;
    for (size_t i = map->count; i > 0; i--) {
        uint64_t lo = map->ranges[i - 1].start, hi = map->ranges[i - 1].end;
        if (lo < floor) lo = floor;
        if (hi > ceiling) hi = ceiling;
        if (hi <= lo || guard > hi - lo || size > hi - lo - guard) continue;
        uint64_t candidate = (hi - guard - size) & ~(alignment - 1u);
        if (candidate >= lo) {
            *start = candidate;
            return 0;
        }
    }
    return -1;
}

/* Prefer the existing boot layout, then a high range, then a low range.
 * The excluded middle is the user stack/TLS boundary. */
int bootmem_find_heap(const struct bootmem *map, uint64_t preferred,
                      uint64_t floor, uint64_t low_end, uint64_t high_start,
                      uint64_t *start, uint64_t *end)
{
    uint64_t best_lo = 0, best_hi = 0;
    const uint64_t minimum = 16u * 1024u * 1024u;
    if (!map || !start || !end || low_end > high_start) return -1;
    for (int pass = 0; pass < 4; pass++) {
        for (size_t i = 0; i < map->count; i++) {
            uint64_t lo = map->ranges[i].start, hi = map->ranges[i].end;
            int low = pass == 1 || pass == 2;
            uint64_t zone_lo = low ? floor : high_start;
            uint64_t zone_hi = low ? low_end : map->limit;
            uint64_t want = pass < 2 ? 128u * 1024u * 1024u : minimum;
            if (lo < floor) lo = floor;
            if (lo < zone_lo) lo = zone_lo;
            if (hi > zone_hi) hi = zone_hi;
            if (hi <= lo || hi - lo < want) continue;
            if (preferred >= lo && preferred < hi && hi - preferred >= want) {
                *start = preferred;
                *end = hi;
                return 0;
            }
            if (hi - lo > best_hi - best_lo) {
                best_lo = lo;
                best_hi = hi;
            }
        }
        if (best_hi > best_lo) break;
    }
    if (best_hi <= best_lo) return -1;
    *start = best_lo;
    *end = best_hi;
    return 0;
}

size_t bootmem_heap_size(uint64_t start, size_t available,
                         uint64_t high_start, size_t object_max)
{
    const size_t minimum = 128ULL * 1024ULL * 1024ULL;
    if (start < high_start || available <= minimum)
        return available;
    size_t object_heap = (available / 2u) & ~(size_t)(PAGE_SIZE_4K - 1u);
    if (object_heap < minimum) object_heap = minimum;
    if (object_heap > object_max) object_heap = object_max;
    return object_heap;
}
