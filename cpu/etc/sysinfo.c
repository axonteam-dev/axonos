#include <sysinfo.h>
#include <stdint.h>
#include <klog.h>
#include <mmio.h>
#include <string.h>
#include <stdio.h>
#include <vbe.h>
#include <bootmem.h>

char sys_cpu_name[64] = "Unknown CPU";
int sys_ram_mb = -1;
int sys_pc_type = 0;
static char dmi_manufacturer[64];
static char dmi_product[128];
static char dmi_board[128];
static char sys_boot_mode_name[32] = "unknown";
static char sys_hv_name[64] = "none";
static char sys_hv_prefix[32] = "native";
static int sys_hv_present = 0;
static uint64_t sys_tsc_hz_hint_value = 0;
static int sys_tsc_hz_hint_exact = 0;

/* Normalize hypervisor vendor string to human-friendly name and prefix. */
static void normalize_hv_vendor(const char *raw, char *out_name, size_t out_name_sz, char *out_prefix, size_t out_prefix_sz) {
    if (!raw || !out_name || !out_prefix) return;
    if (strstr(raw, "VMware") != NULL) {
        strncpy(out_name, "VMware, Inc.", out_name_sz-1); out_name[out_name_sz-1]='\0';
        strncpy(out_prefix, "vmware", out_prefix_sz-1); out_prefix[out_prefix_sz-1]='\0';
        return;
    }
    if (strstr(raw, "TCG") != NULL || strstr(raw, "QEMU") != NULL) {
        strncpy(out_name, "QEMU (TCG)", out_name_sz-1); out_name[out_name_sz-1]='\0';
        strncpy(out_prefix, "kvm", out_prefix_sz-1); out_prefix[out_prefix_sz-1]='\0';
        return;
    }
    if (strstr(raw, "KVMKVM") != NULL || strstr(raw, "KVM") != NULL) {
        strncpy(out_name, "KVM", out_name_sz-1); out_name[out_name_sz-1]='\0';
        strncpy(out_prefix, "kvm", out_prefix_sz-1); out_prefix[out_prefix_sz-1]='\0';
        return;
    }
    if (strstr(raw, "Microsoft") != NULL || strstr(raw, "Hyper-V") != NULL) {
        strncpy(out_name, "Microsoft Hyper-V", out_name_sz-1); out_name[out_name_sz-1]='\0';
        strncpy(out_prefix, "hyperv", out_prefix_sz-1); out_prefix[out_prefix_sz-1]='\0';
        return;
    }
    /* fallback: copy raw */
    strncpy(out_name, raw, out_name_sz-1); out_name[out_name_sz-1]='\0';
    size_t pi = 0;
    for (size_t i = 0; raw[i] != '\0' && pi + 1 < out_prefix_sz; i++) {
        char ch = raw[i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
            if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
            out_prefix[pi++] = ch;
        } else break;
    }
    out_prefix[pi] = '\0';
}

static uint32_t sysinfo_read32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

uint64_t sysinfo_identity_usable_end(uint64_t boot_params_phys)
{
    struct bootmem map;
    if (!boot_params_phys ||
        bootmem_from_linux_e820(&map, (const void *)(uintptr_t)boot_params_phys,
                                4096, 0x100000000ULL) != 0)
        return 0;
    uint64_t end = 0;
    for (size_t i = 0; i < map.count; i++)
        if (map.ranges[i].end > end)
            end = map.ranges[i].end;
    return end;
}

void sysinfo_print_e820(uint64_t boot_params_phys)
{
    const uint8_t *p = (const uint8_t *)(uintptr_t)boot_params_phys;
    if (!p)
        return;
    unsigned count = p[0x1e8];
    if (!count || count > 128)
        return;
    klogprintf("Linux boot protocol E820 physical RAM map:\n");
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *e = p + 0x2d0 + i * 20;
        uint64_t start = (uint64_t)sysinfo_read32(e) |
                         (uint64_t)sysinfo_read32(e + 4) << 32;
        uint64_t len = (uint64_t)sysinfo_read32(e + 8) |
                       (uint64_t)sysinfo_read32(e + 12) << 32;
        uint32_t type = sysinfo_read32(e + 16);
        if (!len || len > UINT64_MAX - start)
            continue;
        const char *type_str = type == 1 ? "usable" :
                               type == 3 ? "ACPI data" :
                               type == 4 ? "ACPI NVS" :
                               type == 5 ? "badram" : "reserved";
        klogprintf("BIOS-e820: [mem 0x%016llx-0x%016llx] %s\n",
                   (unsigned long long)start,
                   (unsigned long long)(start + len - 1), type_str);
    }
}

// Вспомогательная функция CPUID
static void cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    asm volatile("cpuid"
                 : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                 : "a"(leaf), "c"(subleaf));
}

void sysinfo_init(uint64_t boot_params_phys) {
    // Попытка получить бренд-строку (0x80000002..0x80000004)
    uint32_t a,b,c,d;
    uint32_t max_ext = 0;
    asm volatile("cpuid" : "=a"(max_ext) : "a"(0x80000000) : "ebx","ecx","edx");
    if (max_ext >= 0x80000004) {
        char *p = sys_cpu_name;
        for (uint32_t leaf = 0x80000002; leaf <= 0x80000004; leaf++) {
            cpuid(leaf, 0, &a, &b, &c, &d);
            *(uint32_t*)p = a; p += 4;
            *(uint32_t*)p = b; p += 4;
            *(uint32_t*)p = c; p += 4;
            *(uint32_t*)p = d; p += 4;
        }
        // Гарантированный нуль-терминатор
        sys_cpu_name[63] = '\0';
    } else {
        // fallback: базовый идентификатор
        cpuid(0, 0, &a, &b, &c, &d);
        ((uint32_t*)sys_cpu_name)[0] = b;
        ((uint32_t*)sys_cpu_name)[1] = d;
        ((uint32_t*)sys_cpu_name)[2] = c;
        sys_cpu_name[12] = '\0';
    }

    const uint8_t *boot_params = (const uint8_t *)(uintptr_t)boot_params_phys;
    if (boot_params && sysinfo_read32(boot_params + 0x1c0) == 0x34364c45u) {
        sys_pc_type = 0;
        strncpy(sys_boot_mode_name, "UEFI/Linux", sizeof(sys_boot_mode_name) - 1);
    } else if (boot_params) {
        sys_pc_type = 1;
        strncpy(sys_boot_mode_name, "BIOS/Linux", sizeof(sys_boot_mode_name) - 1);
    } else {
        sys_pc_type = 0;
        strncpy(sys_boot_mode_name, "unknown", sizeof(sys_boot_mode_name) - 1);
    }
    sys_boot_mode_name[sizeof(sys_boot_mode_name) - 1] = '\0';

    /* Detect hypervisor via CPUID and read a TSC frequency hint if the platform exposes one. */
    {
        uint32_t max_std = 0, hv_max = 0;
        asm volatile("cpuid" : "=a"(max_std) : "a"(0) : "ebx","ecx","edx");
        cpuid(1, 0, &a, &b, &c, &d);
        if (c & (1u << 31)) {
            cpuid(0x40000000u, 0, &a, &b, &c, &d);
            hv_max = a;
            char hvname[13];
            *(uint32_t*)&hvname[0] = b;
            *(uint32_t*)&hvname[4] = c;
            *(uint32_t*)&hvname[8] = d;
            hvname[12] = '\0';
            normalize_hv_vendor(hvname, sys_hv_name, sizeof(sys_hv_name),
                                sys_hv_prefix, sizeof(sys_hv_prefix));
            sys_hv_present = 1;
            (void)hv_max;
        }
        if (max_std >= 0x15) {
            uint32_t a15, b15, c15, d15;
            cpuid(0x15u, 0, &a15, &b15, &c15, &d15);
            if (a15 != 0 && b15 != 0 && c15 != 0) {
                sys_tsc_hz_hint_value = ((uint64_t)c15 * (uint64_t)b15) / (uint64_t)a15;
                sys_tsc_hz_hint_exact = 1;
            }
        }
        if (sys_tsc_hz_hint_value == 0 && max_std >= 0x16) {
            uint32_t a16, b16, c16, d16;
            cpuid(0x16u, 0, &a16, &b16, &c16, &d16);
            if (a16 != 0)
                sys_tsc_hz_hint_value = (uint64_t)a16 * 1000000ULL;
        }
    }

    // Sum normalized usable E820 ranges; overlapping firmware entries count once.
    sys_ram_mb = -1;
    if (boot_params_phys) {
        struct bootmem map;
        if (bootmem_from_linux_e820(&map, boot_params, 4096, 1ULL << 52) == 0) {
            uint64_t bytes = 0;
            for (size_t i = 0; i < map.count; i++)
                bytes += map.ranges[i].end - map.ranges[i].start;
            uint64_t mib = bytes / (1024ULL * 1024ULL);
            sys_ram_mb = mib > 0x7fffffffULL ? 0x7fffffff : (int)mib;
        }
    }
    /* VBE init moved to kernel_main (heap not yet initialized here) */
}

void detect_hv_and_read_tsc()
{
    uint32_t a,b,c,d;
    uint32_t max_ext = 0;
    asm volatile("cpuid" : "=a"(max_ext) : "a"(0x80000000) : "ebx","ecx","edx");
    if (max_ext >= 0x80000004) {
        char *p = sys_cpu_name;
        for (uint32_t leaf = 0x80000002; leaf <= 0x80000004; leaf++) {
            cpuid(leaf, 0, &a, &b, &c, &d);
            *(uint32_t*)p = a; p += 4;
            *(uint32_t*)p = b; p += 4;
            *(uint32_t*)p = c; p += 4;
            *(uint32_t*)p = d; p += 4;
        }
        // Гарантированный нуль-терминатор
        sys_cpu_name[63] = '\0';
    } else {
        // fallback: базовый идентификатор
        cpuid(0, 0, &a, &b, &c, &d);
        ((uint32_t*)sys_cpu_name)[0] = b;
        ((uint32_t*)sys_cpu_name)[1] = d;
        ((uint32_t*)sys_cpu_name)[2] = c;
        sys_cpu_name[12] = '\0';
    }
    uint32_t max_std = 0, hv_max = 0;
    asm volatile("cpuid" : "=a"(max_std) : "a"(0) : "ebx","ecx","edx");
    /* Check hypervisor-present bit (ECX bit 31 of CPUID leaf 1) */
    cpuid(1, 0, &a, &b, &c, &d);
    if (c & (1u << 31)) {
        /* read hypervisor vendor string via 0x40000000 */
        cpuid(0x40000000u, 0, &a, &b, &c, &d);
        hv_max = a;
        char hvname[13];
        *(uint32_t*)&hvname[0] = b;
        *(uint32_t*)&hvname[4] = c;
        *(uint32_t*)&hvname[8] = d;
        hvname[12] = '\0';
        char hv_display[64];
        char hv_prefix[32];
        normalize_hv_vendor(hvname, hv_display, sizeof(hv_display), hv_prefix, sizeof(hv_prefix));
        /* Prefer DMI if available (prints nicer vendor/product strings). Print SMBIOS/DMI earlier; here print hypervisor detection. */
        klogprintf("Hypervisor detected: %s\n", hv_display);

        /* Try CPUID 0x15 if available: provides crystal clock (ECX), numerator (EBX), denominator (EAX) */
        if (max_std >= 0x15) {
            uint32_t a15,b15,c15,d15;
            cpuid(0x15u, 0, &a15, &b15, &c15, &d15);
                if (a15 != 0 && b15 != 0 && c15 != 0) {
                    uint64_t crystal_hz = (uint64_t)c15;
                    uint64_t tsc_hz = (crystal_hz * (uint64_t)b15) / (uint64_t)a15;
                    klogprintf("%s: TSC freq read from hypervisor : %llu.%03llu MHz\n",
                        hv_prefix, (unsigned long long)(tsc_hz / 1000000ULL),
                        (unsigned long long)((tsc_hz / 1000ULL) % 1000ULL));
                    klogprintf("%s: Host bus clock speed read from hypervisor : %llu Hz\n", hv_prefix, (unsigned long long)crystal_hz);
                    /* Provide a simple clock offset estimate (0 for now) to match kernel flavor output */
                    klogprintf("%s: using clock offset of %llu ns\n", hv_prefix, (unsigned long long)0);
            } else {
                /* Try CPUID 0x16 (base frequency in MHz) as a fallback */
                if (max_std >= 0x16) {
                    uint32_t a16,b16,c16,d16;
                    cpuid(0x16u, 0, &a16, &b16, &c16, &d16);
                    if (a16 != 0) {
                            uint64_t tsc_hz = (uint64_t)a16 * 1000000ULL;
                            klogprintf("%s: TSC freq read from hypervisor : %llu.%03llu MHz\n",
                                hv_prefix, (unsigned long long)(tsc_hz / 1000000ULL),
                                (unsigned long long)((tsc_hz / 1000ULL) % 1000ULL));
                    }
                }
            }
        } else {
            /* CPUID 0x15 not available; attempt CPUID 0x16 */
            if (max_std >= 0x16) {
                uint32_t a16,b16,c16,d16;
                cpuid(0x16u, 0, &a16, &b16, &c16, &d16);
                if (a16 != 0) {
                    uint64_t tsc_hz = (uint64_t)a16 * 1000000ULL;
                    klogprintf("%s: TSC freq read from hypervisor : %llu.%03llu MHz\n",
                        hv_prefix, (unsigned long long)(tsc_hz / 1000000ULL),
                        (unsigned long long)((tsc_hz / 1000ULL) % 1000ULL));
                }
            }
        }
    }
}

/* Scan memory for SMBIOS entry point and print DMI vendor/product when found.
   Minimal implementation: searches 0xF0000..0x100000 for "_SM_" and parses table. */
void sysinfo_print_dmi(void) {
    const uint32_t start = 0x000F0000u;
    const uint32_t end = 0x00100000u;
    for (uint32_t addr = start; addr < end; addr += 16) {
        void *m = mmio_map_phys(addr, 0x20);
        if (!m) continue;
        const uint8_t *p = (const uint8_t*)m;
        if (!(p[0] == '_' && p[1] == 'S' && p[2] == 'M' && p[3] == '_')) continue;
        /* SMBIOS 32-bit entry */
        uint8_t major = p[0x06];
        uint8_t minor = p[0x07];
        klogprintf("SMBIOS %u.%u present.\n", (unsigned)major, (unsigned)minor);
        /* DMI length at offset 0x16, table addr at 0x18 */
        uint16_t dmi_len = *(const uint16_t*)(p + 0x16);
        uint32_t table_addr = *(const uint32_t*)(p + 0x18);
        if (dmi_len == 0 || table_addr == 0) continue;
        void *table = mmio_map_phys((uint64_t)table_addr, dmi_len);
        if (!table) continue;
        const uint8_t *t = (const uint8_t*)table;
        uint32_t off = 0;
        const char *manufacturer = NULL;
        const char *product = NULL;
        const char *board = NULL;
        while (off + 4 <= dmi_len) {
            uint8_t type = t[off + 0];
            uint8_t len = t[off + 1];
            if (len < 4 || off + len > dmi_len) break;
            /* pointers to formatted area and strings */
            const uint8_t *fmt = &t[off];
            const uint8_t *str = &t[off + len];
            /* find end of strings area */
            const uint8_t *s = str;
            int found_terminator = 0;
            while ((uint32_t)(s - t) < dmi_len) {
                if (s[0] == 0 && s[1] == 0) { found_terminator = 1; s += 2; break; }
                /* advance to next string */
                while ((uint32_t)(s - t) < dmi_len && *s) s++;
                if ((uint32_t)(s - t) < dmi_len) s++; else break;
            }
            /* Process type 1 (System Information) */
            if (type == 1) {
                /* Manufacturer string index at offset 0x04, Product at 0x05 (if present) */
                if (len > 4) {
                    uint8_t mi = fmt[4];
                    uint8_t pi = (len > 5) ? fmt[5] : 0;
                    /* lookup strings: index 1..n */
                    const char *cur = (const char*)str;
                    int idx = 1;
                    const char *man = NULL;
                    const char *prod = NULL;
                    while ((uint32_t)(cur - (const char*)t) < dmi_len && *cur) {
                        if (idx == mi) man = cur;
                        if (idx == pi) prod = cur;
                        /* move to next */
                        while ((uint32_t)(cur - (const char*)t) < dmi_len && *cur) cur++;
                        if ((uint32_t)(cur - (const char*)t) < dmi_len) cur++; else break;
                        idx++;
                    }
                    if (man) manufacturer = man;
                    if (prod) product = prod;
                }
            }
            /* Process type 2 (Baseboard Information) */
            if (type == 2) {
                if (len > 4) {
                    uint8_t bi_man = fmt[4];
                    uint8_t bi_prod = (len > 5) ? fmt[5] : 0;
                    const char *cur = (const char*)str;
                    int idx = 1;
                    const char *bman = NULL;
                    const char *bprod = NULL;
                    while ((uint32_t)(cur - (const char*)t) < dmi_len && *cur) {
                        if (idx == bi_man) bman = cur;
                        if (idx == bi_prod) bprod = cur;
                        while ((uint32_t)(cur - (const char*)t) < dmi_len && *cur) cur++;
                        if ((uint32_t)(cur - (const char*)t) < dmi_len) cur++; else break;
                        idx++;
                    }
                    if (bman) board = bman;
                    else if (bprod) board = bprod;
                }
            }
            /* advance to next structure (skip strings area) */
            if (!found_terminator) break;
            off = (uint32_t)( (s - t) );
        }
        /* if we have at least system info, copy and print a DMI line */
        if (manufacturer || product || board) {
            if (!manufacturer) manufacturer = "Unknown";
            if (!product) product = "";
            strncpy(dmi_manufacturer, manufacturer, sizeof(dmi_manufacturer)-1);
            dmi_manufacturer[sizeof(dmi_manufacturer)-1] = '\0';
            if (board && board[0]) {
                char combined[256];
                snprintf(combined, sizeof(combined), "%s %s/%s", dmi_manufacturer, product, board);
                strncpy(dmi_product, combined, sizeof(dmi_product)-1);
                dmi_product[sizeof(dmi_product)-1] = '\0';
                klogprintf("DMI: %s\n", dmi_product);
            } else {
                strncpy(dmi_product, product, sizeof(dmi_product)-1);
                dmi_product[sizeof(dmi_product)-1] = '\0';
                klogprintf("DMI: %s %s\n", dmi_manufacturer, dmi_product);
            }
            return;
        }
        /* if we get here, no useful info; continue scanning */
    }
}

void sysinfo_print_platform(void) {
    if (sys_ram_mb >= 0)
        klogprintf("platform: boot=%s cpu=\"%s\" ram=%d MiB\n",
                   sys_boot_mode_name, sys_cpu_name, sys_ram_mb);
    else
        klogprintf("platform: boot=%s cpu=\"%s\" ram=unknown\n",
                   sys_boot_mode_name, sys_cpu_name);
    if (sys_hv_present)
        klogprintf("platform: hypervisor=%s\n", sys_hv_name);
    else
        klogprintf("platform: hypervisor=none\n");
    if (sys_tsc_hz_hint_value != 0) {
        uint64_t mhz_whole = sys_tsc_hz_hint_value / 1000000ULL;
        uint64_t mhz_frac = (sys_tsc_hz_hint_value % 1000000ULL) / 1000ULL;
        klogprintf("platform: TSC frequency hint=%llu.%03llu MHz%s\n",
                   (unsigned long long)mhz_whole,
                   (unsigned long long)mhz_frac,
                   sys_tsc_hz_hint_exact ? " (CPUID.15 exact)" : " (CPUID.16 nominal)");
    }
}

const char* sysinfo_cpu_name(void) { return sys_cpu_name; }
int sysinfo_ram_mb(void) { return sys_ram_mb; }
int sysinfo_pc_type(void) { return sys_pc_type; }
const char* sysinfo_boot_mode(void) { return sys_boot_mode_name; }
const char* sysinfo_hypervisor_name(void) { return sys_hv_name; }
int sysinfo_is_hypervisor(void) { return sys_hv_present; }
uint64_t sysinfo_tsc_hz_hint(void) { return sys_tsc_hz_hint_value; }
int sysinfo_tsc_hz_hint_is_exact(void) { return sys_tsc_hz_hint_exact; }
