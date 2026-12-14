/* Snapshot-specific experimental handoff. See run-kernel.py and README. */
#include <stdint.h>
#include <bootmem.h>
#include "linux_bridge.h"
#include "linux_handoff_manifest.h" /* generated from an allowlisted snapshot */

extern uint8_t __bridge_start[], __bridge_end[];
extern const uint8_t lab_stub_start[], lab_stub_end[];
extern void linux_handoff_jump(uint32_t mb2, uint32_t entry) __attribute__((noreturn));
static uint8_t mb2[8192] __attribute__((aligned(8)));
static struct bootmem map;

static uint32_t r32(const uint8_t *p)
{ return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | p[1]<<8); }
static void out8(uint16_t port, uint8_t v) { __asm__ volatile("outb %0,%1" : : "a"(v), "Nd"(port)); }
static uint8_t in8(uint16_t port) { uint8_t v; __asm__ volatile("inb %1,%0" : "=a"(v) : "Nd"(port)); return v; }
static void print(const char *s)
{ while (*s) { while (!(in8(0x3fd) & 0x20)) {} out8(0x3f8, *s++); } }
static void hex(uint32_t x)
{ const char *d = "0123456789abcdef"; for (int i=28;i>=0;i-=4) { char s[2]={d[(x>>i)&15],0}; print(s); } }
static void stop(const char *why) __attribute__((noreturn));
static void stop(const char *why)
{ print("LINUX_HANDOFF STOP "); print(why); print("\n"); for (;;) __asm__ volatile("cli; hlt"); }
static int overlap(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{ return a < d && c < b; }

void linux_boot_main(const uint8_t *p)
{
    out8(0x3f9,0); out8(0x3fb,0x80); out8(0x3f8,1);
    out8(0x3f9,0); out8(0x3fb,3); out8(0x3fa,0xc7); out8(0x3fc,0x0b);
    /* BIOS and GRUB EFI legacy inputs are both accepted; EFI metadata is
     * validated by efi_check_grub_legacy() inside linux_bridge_build(). */
    uint32_t cmd = r32(p+0x228), rd = r32(p+0x218), size = r32(p+0x21c);
    uint32_t plen = 0;
    uint64_t rdend = (uint64_t)rd + size;
    if (!cmd || !rd || !size || rdend > 0xffffffffULL) stop("boot data");
    const char *line = (const char *)(uintptr_t)cmd;
    while (plen < 2048 && line[plen]) plen++;
    if (plen == 2048) stop("cmdline");
    if ((uint32_t)(lab_stub_end-lab_stub_start) != LAB_STUB_FILE_SIZE) stop("stub length");
    struct linux_bridge_locations loc = {
        (uint32_t)(uintptr_t)p, cmd, (uint32_t)(uintptr_t)__bridge_start,
        (uint32_t)(uintptr_t)__bridge_end, (uint32_t)(uintptr_t)mb2
    };
    int msize = linux_bridge_build(p,line,&loc,mb2,sizeof mb2);
    if (msize < 0) { print("LINUX_HANDOFF bridge_error="); hex((uint32_t)msize); print("\n"); stop("boot_params or MB2"); }
    if (rdend <= rd || size < 6 ||
        !((*(const uint32_t *)(uintptr_t)rd == 0x73717368u) ||
          (((const uint8_t *)(uintptr_t)rd)[0]=='0' &&
           ((const uint8_t *)(uintptr_t)rd)[1]=='7' &&
           ((const uint8_t *)(uintptr_t)rd)[2]=='0' &&
           ((const uint8_t *)(uintptr_t)rd)[3]=='7' &&
           ((const uint8_t *)(uintptr_t)rd)[4]=='0' &&
           (((const uint8_t *)(uintptr_t)rd)[5]=='1' ||
            ((const uint8_t *)(uintptr_t)rd)[5]=='2')))) stop("initrd magic");
    /* Reserve legacy VGA even when the rebuilt stub suppresses its own writes. */
    uint64_t fb = 0xb8000, fbe = 0xb8000 + 4000;
    if (p[0xf] == 0x23 || p[0xf] == 0x70) {
        fb = r32(p+0x18);
        if (r32(p+0x36)&2) fb |= (uint64_t)r32(p+0x3a)<<32;
        fbe = fb + (r32(p+0x1c0) ? r32(p+0x1c) : (uint64_t)r16(p+0x24)*r16(p+0x14));
        if (overlap(fb,fbe,0xb8000,0xb8000+4000)) stop("VGA framebuffer overlap");
    }
    struct linux_bridge_range live[] = {
        {(uintptr_t)p,(uint64_t)(uintptr_t)p+4096},
        {cmd,(uint64_t)cmd+plen+1}, {rd,rdend},
        {loc.bridge_start,loc.bridge_end}, {fb,fbe},
        {0xb8000,0xb8000+4000},
        {r32(p+0x1d0), (uint64_t)r32(p+0x1d0)+r32(p+0x1d4)}
    };
    struct linux_bridge_range stub_writes[] = LAB_STUB_RANGES;
    struct linux_bridge_range kernel_writes[] = LAB_PAYLOAD_RANGES;
    /* Write windows include full scratch capacity, not just decompressed size.
     * The executable bridge becomes dead only after jumping into the stub;
     * its MB2 tags must first be preserved in the stub's private BSS. */
    struct linux_bridge_range scratch_and_stub[] = LAB_STUB_AND_SCRATCH_RANGES;
    for (unsigned i=0;i<4;i++)
        if (overlap(0xb8000,0xb8000+4000,live[i].start,live[i].end))
            stop("VGA live overlap");
    if (linux_bridge_check_writes(p,scratch_and_stub,LAB_STUB_COUNT+1,live,r32(p+0x1c0)?7:6))
        stop("stub/scratch overlap or E820");
    struct linux_bridge_range after_jump[] = {
        live[0],live[1],live[2],live[4],live[5],
        {LAB_STUB_START,LAB_STUB_END}, {0x05000000,0x06000000}, live[6]
    };
    if (linux_bridge_check_writes(p,kernel_writes,LAB_PAYLOAD_COUNT,after_jump,r32(p+0x1c0)?8:7))
        stop("payload overlap or E820");
    /* Replicate current snapshot's deterministic guarded initrd parking plan.
     * MB2 copy lives inside [LAB_STUB_START, LAB_STUB_END). The module source
     * may overlap the selected destination because the stub uses memmove. */
    uint32_t modoff = 0;
    for (uint32_t o=8; o<(uint32_t)msize-8;) {
        uint32_t type=r32(mb2+o), len=r32(mb2+o+4);
        if (len<8 || len>(uint32_t)msize-o) stop("tag bounds");
        if (type==3) { if (modoff) stop("multiple modules"); modoff=o; }
        o += (len+7u)&~7u;
    }
    uint64_t park;
    if (!modoff ||
        bootmem_from_multiboot_except_module(&map,0x36d76289u,mb2,0x100000000ULL,modoff) ||
        bootmem_reserve(&map,0,LAB_STUB_END) ||
        bootmem_find_topdown(&map,size,0x200000,0x10000000,0x100000000ULL,0x1000000,&park) ||
        park+size > 0xffffffffULL ||
        overlap(park,park+size,fb,fbe) ||
        overlap(park,park+size,0xb8000,0xb8000+4000))
        stop("initrd park");
    print("LINUX_HANDOFF PRECHECK_OK mb2="); hex((uintptr_t)mb2);
    print(" initrd="); hex(rd); print(" park="); hex((uint32_t)park);
    print(" size="); hex(size); print("\n");
    /* All destinations and their lifetimes were validated above. Segment
     * offsets/sizes come from the SHA-256-pinned ELF snapshot. */
    static const uint32_t offsets[] = LAB_STUB_OFFSETS;
    static const uint32_t filesizes[] = LAB_STUB_FILESIZES;
    for (unsigned i=0;i<LAB_STUB_COUNT;i++) {
        uint8_t *dst=(uint8_t *)(uintptr_t)stub_writes[i].start;
        const uint8_t *src=lab_stub_start+offsets[i];
        uint32_t mem=(uint32_t)(stub_writes[i].end-stub_writes[i].start);
        for (uint32_t j=0;j<filesizes[i];j++) dst[j]=src[j];
        for (uint32_t j=filesizes[i];j<mem;j++) dst[j]=0;
    }
    print("LINUX_HANDOFF JUMP stub32\n");
    linux_handoff_jump((uint32_t)(uintptr_t)mb2,LAB_STUB_ENTRY);
}
