#include "efi_check.h"
#include <bootmem.h>
#include <stddef.h>
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static uint64_t r64(const uint8_t *p) { return (uint64_t)r32(p) | (uint64_t)r32(p+4)<<32; }
static int overlap(uint64_t a,uint64_t b,uint64_t c,uint64_t d) { return a<d && c<b; }
static uint32_t crc(const uint8_t *p,uint32_t n) {
    uint32_t c=~0u;
    for(uint32_t i=0;i<n;i++) { uint8_t b=(i>=16 && i<20)?0:p[i]; c ^= b; for(int k=0;k<8;k++) c=(c>>1) ^ (0xedb88320u & (0u-(c&1u))); }
    return ~c;
}
/* Negative codes identify rejection category; zero is only structural validity. */
int efi_check_grub_legacy(const uint8_t *p) {
    struct bootmem em;
    if (!p || r32(p+0x1c0)!=0x34364c45u || p[0x210]!=0x72 || r64(p+0x250)) return -1;
    uint32_t ds=r32(p+0x1c8), ver=r32(p+0x1cc), ma=r32(p+0x1d0), ms=r32(p+0x1d4);
    uint32_t st=r32(p+0x1c4), param=(uint32_t)(uintptr_t)p;
    if (r32(p+0x1d8) || r32(p+0x1dc) || ds<40 || ds>256 || (ds&7) || ver!=1 || !ms || ms%ds || ms/ds>256 || !st || (st&7)) return -2;
    /* Specific GRUB low-memory layout bounds the dereference, not arbitrary EFI. */
    if (param<0x10000 || param>0x8e000 || ma<param+4096 || ma>0x90000 || ms>0x90000-ma || (ma&7)) return -3;
    const uint8_t *m=(const uint8_t *)(uintptr_t)ma;
    uint64_t prev=0; int systab_owner=0, map_owner=0;
    for (uint32_t i=0;i<ms;i+=ds) {
        const uint8_t *e=m+i; uint32_t type=r32(e); uint64_t a=r64(e+8), pages=r64(e+24), attr=r64(e+32);
        if(type>15 || !pages || (a&4095) || pages>(UINT64_MAX-a)/4096 || (i && a<prev)) return -4;
        uint64_t end=a+pages*4096; prev=end;
        if ((uint64_t)ma>=a && (uint64_t)ma+ms<=end && (type==1 || type==2 || type==3 || type==4 || type==7) && !(attr>>63)) map_owner=1;
        if ((uint64_t)st>=a && (uint64_t)st+120<=end && type==6 && (attr>>63)) systab_owner=1;
    }
    if (!map_owner) return -5;
    if (!systab_owner) return -6;
    /* Check all originally usable E820 pages against the final EFI map.
       Holes and any EFI runtime or non-reclaimable descriptor reject. */
    if(bootmem_from_linux_e820(&em,p,4096,0x100000000ULL)) return -7;
    for(size_t j=0;j<em.count;j++) {
        uint64_t cur=em.ranges[j].start, end=em.ranges[j].end;
        for(uint32_t i=0;i<ms && cur<end;i+=ds) {
            const uint8_t *e=m+i; uint64_t a=r64(e+8), b=a+r64(e+24)*4096, attr=r64(e+32); uint32_t t=r32(e);
            if(b<=cur) continue;
            if(a>cur || (attr>>63) || !(t==1 || t==2 || t==3 || t==4 || t==7)) return -8;
            cur=b<end?b:end;
        }
        if(cur!=end) return -8;
    }
    const uint8_t *s=(const uint8_t *)(uintptr_t)st;
    if(r64(s)!=0x5453595320494249ULL) return -9;
    uint32_t hs=r32(s+12); if(hs<120 || hs>120 || r32(s+20) || crc(s,hs)!=r32(s+16)) return -10;
    /* live buffers may not overlap EFI descriptor buffer / system table */
    uint64_t rd=r32(p+0x218), re=rd+r32(p+0x21c), cmd=r32(p+0x228);
    if(!rd || re<=rd || re>0x100000000ULL || !cmd || cmd>0xfffff800u ||
       overlap(ma,(uint64_t)ma+ms,rd,re) || overlap(ma,(uint64_t)ma+ms,cmd,cmd+2048) ||
       overlap(st,(uint64_t)st+hs,rd,re) || overlap(st,(uint64_t)st+hs,cmd,cmd+2048) ||
       overlap(ma,(uint64_t)ma+ms,param,(uint64_t)param+4096)) return -11;
    return 0;
}
