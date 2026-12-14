/* Experimental, fail-closed BIOS Linux boot_params -> Multiboot2 tag builder.
 * No writes to the output occur until every input and its size is validated. */
#include "linux_bridge.h"
#include <bootmem.h>
#include "efi_check.h"

static uint16_t r16(const uint8_t *p) { return (uint16_t)p[0] | (uint16_t)p[1] << 8; }
static uint32_t r32(const uint8_t *p) { return (uint32_t)r16(p) | (uint32_t)r16(p + 2) << 16; }
static uint64_t r64(const uint8_t *p) { return (uint64_t)r32(p) | (uint64_t)r32(p + 4) << 32; }
static void w32(uint8_t *p, uint32_t x) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(x >> (8*i)); }
static void w64(uint8_t *p, uint64_t x) { w32(p, (uint32_t)x); w32(p+4, (uint32_t)(x >> 32)); }
static int overlap(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{ return a < d && c < b; }
static size_t align8(size_t n) { return (n + 7u) & ~(size_t)7; }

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

int linux_bridge_build(const uint8_t *p, const char *cmd,
                       const struct linux_bridge_locations *l,
                       uint8_t *out, size_t capacity)
{
    struct bootmem map;
    uint32_t rd, size, count, width = 0, height = 0, pitch = 0, bpp = 0;
    uint64_t fb = 0, fbend = 0, rdend, cmdend, pend, outend;
    size_t n = 0, total, off, mmap_size;
    int graphics = 0;
    uint32_t efimap = 0, efisz = 0, efids = 0, efires = 0;
    int efi;
    if (!p || !cmd || !l || !out || (l->output & 7) ||
        !l->params || !l->cmdline || l->bridge_end <= l->bridge_start)
        return -1;
    efi = r32(p + 0x1c0) != 0;
    if (r64(p + 0x250) || r32(p + 0xc0) || r32(p + 0xc4) ||
        r32(p + 0xc8))
        return -1; /* unsupported setup_data, high pointers, or EFI handoff */
    if (efi) {
        int status = efi_check_grub_legacy(p);
        if (status) return -100 + status;
        efimap = r32(p+0x1d0); efisz = r32(p+0x1d4); efids = r32(p+0x1c8);
        const uint8_t *m = (const uint8_t *)(uintptr_t)efimap;
        for (uint32_t i=0; i<efisz; i+=efids) {
            uint32_t t=r32(m+i); uint64_t attr=r64(m+i+32);
            if ((attr>>63) || !(t==1 || t==2 || t==3 || t==4 || t==7)) efires++;
        }
    }
    if (bootmem_from_linux_e820(&map, p, 4096, 0x100000000ULL))
        return -1;
    count = p[0x1e8];
    rd = r32(p + 0x218); size = r32(p + 0x21c);
    rdend = (uint64_t)rd + size;
    pend = (uint64_t)l->params + 4096;
    while (n < 2048 && cmd[n]) n++;
    if (n == 2048 || !rd || !size || rdend > 0xffffffffULL ||
        pend > 0x100000000ULL)
        return -1;
    cmdend = (uint64_t)l->cmdline + n + 1;
    if (cmdend > 0x100000000ULL ||
        !bootmem_is_free(&map, rd, rdend) ||
        !bootmem_is_free(&map, l->bridge_start, l->bridge_end) ||
        overlap(rd, rdend, l->bridge_start, l->bridge_end) ||
        overlap(rd, rdend, l->params, pend) ||
        overlap(rd, rdend, l->cmdline, cmdend) ||
        overlap(l->params, pend, l->cmdline, cmdend) ||
        overlap(l->bridge_start, l->bridge_end, l->params, pend) ||
        overlap(l->bridge_start, l->bridge_end, l->cmdline, cmdend))
        return -1;
    if (efi && (overlap(efimap,(uint64_t)efimap+efisz, l->bridge_start,l->bridge_end) ||
                overlap(efimap,(uint64_t)efimap+efisz,rd,rdend) ||
                overlap(efimap,(uint64_t)efimap+efisz,l->params,pend) ||
                overlap(efimap,(uint64_t)efimap+efisz,l->cmdline,cmdend))) return -1;
    /* Only known BIOS VGA text and VESA direct-colour formats are accepted. */
    if (p[0x0f] == 0x23 || p[0x0f] == 0x70) {
        graphics = 1;
        width = r16(p + 0x12); height = r16(p + 0x14);
        bpp = r16(p + 0x16); pitch = r16(p + 0x24);
        fb = r32(p + 0x18);
        if (r32(p + 0x36) & 2) fb |= (uint64_t)r32(p + 0x3a) << 32;
        if (!fb || !width || !height || (bpp != 24 && bpp != 32) ||
            pitch < width * (bpp / 8) ||
            !p[0x26] || !p[0x28] || !p[0x2a] ||
            p[0x26] > 8 || p[0x28] > 8 || p[0x2a] > 8 ||
            p[0x27] + p[0x26] > bpp || p[0x29] + p[0x28] > bpp ||
            p[0x2b] + p[0x2a] > bpp)
            return -1;
        /* Reject overlapping colour masks. */
        uint64_t red = ((1ULL << p[0x26]) - 1) << p[0x27];
        uint64_t green = ((1ULL << p[0x28]) - 1) << p[0x29];
        uint64_t blue = ((1ULL << p[0x2a]) - 1) << p[0x2b];
        if ((red & green) || (red & blue) || (green & blue)) return -1;
    } else if (p[0x0f] <= 1 && (p[6] <= 3 || p[6] == 7)) {
        width = p[7]; height = p[0x0e]; bpp = 16;
        pitch = width * 2; fb = p[6] == 7 ? 0xb0000 : 0xb8000;
        if (!width || !height) return -1;
    } else return -1; /* Palette and unknown modes: fail closed */
    fbend = fb + (uint64_t)pitch * height;
    if (efi) {
        if (p[0x0f] != 0x70 || !r32(p+0x1c) || r32(p+0x1c) < (uint64_t)pitch*height) return -1;
        fbend = fb + r32(p+0x1c);
    }
    if (fbend <= fb || overlap(fb, fbend, rd, rdend) ||
        overlap(fb, fbend, l->bridge_start, l->bridge_end) ||
        overlap(fb, fbend, l->params, pend) ||
        overlap(fb, fbend, l->cmdline, cmdend) ||
        (efi && overlap(fb,fbend,efimap,(uint64_t)efimap+efisz)))
        return -1;
    if (efi) {
        if (bootmem_free_bytes(&map, fb, fbend)) return -1;
        const uint8_t *m=(const uint8_t *)(uintptr_t)efimap;
        for (uint32_t i=0;i<efisz;i+=efids) {
            uint64_t a=r64(m+i+8), b=a+r64(m+i+24)*4096;
            if (overlap(fb,fbend,a,b) && r32(m+i)!=11) return -1;
        }
    }
    /* mmap plus three explicit reservations: original boot_params, command
     * line and the live bridge. Module and framebuffer tags reserve theirs. */
    mmap_size = 16 + ((size_t)count + 3 + (efi ? 2 + efires : 0)) * 24;
    total = 8 + align8(8 + n + 1) + align8(16 + 7) +
            align8(mmap_size) + align8(graphics ? 38 : 32) + (efi ? align8(16 + efisz) + align8(16) : 0) + 8;
    outend = (uint64_t)l->output + total;
    if (total > capacity || outend > l->bridge_end ||
        l->output < l->bridge_start || outend > 0x100000000ULL)
        return -1;
    for (size_t i = 0; i < total; i++) out[i] = 0;
    w32(out, (uint32_t)total);
    off = 8;
    w32(out + off, 1); w32(out + off + 4, (uint32_t)(8 + n + 1));
    for (size_t i = 0; i <= n; i++) out[off + 8 + i] = (uint8_t)cmd[i];
    off += align8(8 + n + 1);
    w32(out + off, 3); w32(out + off + 4, 23);
    w32(out + off + 8, rd); w32(out + off + 12, (uint32_t)rdend);
    out[off+16]='i'; out[off+17]='n'; out[off+18]='i';
    out[off+19]='t'; out[off+20]='f'; out[off+21]='s';
    off += align8(23);
    w32(out + off, 6); w32(out + off + 4, (uint32_t)mmap_size);
    w32(out + off + 8, 24);
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = p + 0x2d0 + 20*i;
        uint8_t *d = out + off + 16 + 24*i;
        w64(d, r64(e)); w64(d+8, r64(e+8)); w32(d+16, r32(e+16));
    }
    uint8_t *e = out + off + 16 + 24*count;
    w64(e, l->params); w64(e+8, 4096); w32(e+16, 2);
    e += 24; w64(e, l->cmdline); w64(e+8, n+1); w32(e+16, 2);
    e += 24; w64(e, l->bridge_start); w64(e+8, l->bridge_end-l->bridge_start); w32(e+16, 2);
    if (efi) {
        e+=24; w64(e,efimap); w64(e+8,efisz); w32(e+16,2);
        e+=24; w64(e,fb); w64(e+8,fbend-fb); w32(e+16,2);
        const uint8_t *m=(const uint8_t *)(uintptr_t)efimap;
        for(uint32_t i=0; i<efisz; i+=efids) {
            uint32_t t=r32(m+i); uint64_t attr=r64(m+i+32);
            if ((attr>>63) || !(t==1 || t==2 || t==3 || t==4 || t==7)) {
                e+=24; w64(e,r64(m+i+8)); w64(e+8,r64(m+i+24)*4096); w32(e+16,2);
            }
        }
    }
    off += align8(mmap_size);
    w32(out+off, 8); w32(out+off+4, graphics ? 38 : 32);
    w64(out+off+8, fb); w32(out+off+16, pitch);
    w32(out+off+20, width); w32(out+off+24, height);
    out[off+28] = (uint8_t)bpp; out[off+29] = graphics ? 1 : 2;
    if (graphics) {
        out[off+32] = p[0x27]; out[off+33] = p[0x26];
        out[off+34] = p[0x29]; out[off+35] = p[0x28];
        out[off+36] = p[0x2b]; out[off+37] = p[0x2a];
    }
    off += align8(graphics ? 38 : 32);
    if (efi) {
        w32(out+off,17); w32(out+off+4,16+efisz);
        w32(out+off+8,efids); w32(out+off+12,r32(p+0x1cc));
        const uint8_t *m=(const uint8_t *)(uintptr_t)efimap;
        for(uint32_t i=0;i<efisz;i++) out[off+16+i]=m[i];
        off+=align8(16+efisz);
        w32(out+off,12); w32(out+off+4,16); w64(out+off+8,r64(p+0x1c4) & 0xffffffffULL);
        off+=16;
    }
    w32(out+off+4, 8); /* end tag */
    return (int)total;
}
