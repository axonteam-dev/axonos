/* Linux 6.6 LTS loadable-module support for AxonOS.
 *
 * This is a strict ET_REL/EM_X86_64 loader for genuine Linux .ko objects.
 * It intentionally does not reuse core/elf.c (userspace ET_EXEC/ET_DYN).
 * Only a curated ABI is exported; a .ko that needs unexported Linux kernel
 * internals is rejected instead of being partially linked.
 */
#include <kmod.h>
#include <kmod_elf.h>
#include <stdarg.h>
#include <string.h>
#include <heap.h>
#include <spinlock.h>
#include <paging.h>
#include <vga.h>
#include <autofs_vfs.h>

#ifndef EI_MAG0
#define EI_MAG0 0
#endif
#ifndef ERANGE
#define ERANGE 34
#endif
#ifndef INT32_MAX
#define INT32_MAX 0x7fffffffL
#endif
#ifndef INT32_MIN
#define INT32_MIN (-0x7fffffffL - 1L)
#endif
#ifndef UINT16_MAX
#define UINT16_MAX 0xffffu
#endif
#ifndef EPERM
#define EPERM 1
#endif
#ifndef ENOENT
#define ENOENT 2
#endif
#ifndef EFAULT
#define EFAULT 14
#endif
#ifndef EINVAL
#define EINVAL 22
#endif
#ifndef ENOMEM
#define ENOMEM 12
#endif
#ifndef ENOSYS
#define ENOSYS 38
#endif
#ifndef ENOEXEC
#define ENOEXEC 8
#endif
#ifndef EIO
#define EIO 5
#endif
#ifndef EBUSY
#define EBUSY 16
#endif
#ifndef EEXIST
#define EEXIST 17
#endif
#ifndef EACCES
#define EACCES 13
#endif
#ifndef EOPNOTSUPP
#define EOPNOTSUPP 95
#endif

#define KMOD_VERMAGIC_PREFIX "6.6."
#define KMOD_THIS_MODULE_SECTION ".gnu.linkonce.this_module"

typedef struct kmod_module {
    struct kmod_module *next;
    char name[KMOD_NAME_LEN];
    uint8_t *base;
    size_t size;
    uint64_t this_module;
    void (*exit)(void);
    uint32_t state;
    uint64_t taint;
} kmod_module_t;

typedef struct {
    const char *vermagic;
    const char *license;
    const char *depends;
    const char *name;
    int has_params;
} kmod_modinfo_t;

typedef struct {
    const char *name;
    uint64_t addr;
    uint64_t crc;
    int gpl_only;
} kmod_export_t;

/* A single Linux 6.6 LTS x86-64 ABI profile.  Keeping offsets in one place
 * avoids silently writing a 6.6 list_head at the old 4-byte offset. */
typedef struct {
    uint32_t module_size;
    uint32_t state_offset;
    uint32_t list_offset;
    uint32_t name_offset;
    uint32_t init_offset;
    uint32_t exit_offset;
    uint32_t name_len;
    const char *vermagic_flags;
} kmod_abi_profile_t;

static const kmod_abi_profile_t kmod_abi_linux66 = {
    .module_size = KMOD_LINUX66_MODULE_SIZE,
    .state_offset = KMOD_THIS_MODULE_STATE_OFFSET,
    .list_offset = KMOD_THIS_MODULE_LIST_OFFSET,
    .name_offset = KMOD_THIS_MODULE_NAME_OFFSET,
    .init_offset = KMOD_THIS_MODULE_INIT_OFFSET,
    .exit_offset = KMOD_THIS_MODULE_EXIT_OFFSET,
    .name_len = KMOD_THIS_MODULE_NAME_LEN,
    .vermagic_flags = KMOD_LINUX66_VERMAGIC_FLAGS,
};

static spinlock_t kmod_lock;
static kmod_module_t *kmod_modules;

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16;
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static void wr32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

static int range_ok(size_t total, uint64_t off, uint64_t size)
{
    return off <= total && size <= (uint64_t)total - off;
}

static void kmod_vprintk(const char *fmt, va_list ap)
{
    char buf[1024];
    size_t n;

    /* Linux KERN_* macros use SOH + level digit. */
    if (fmt && fmt[0] == '\001' && fmt[1] >= '0' && fmt[1] <= '7') fmt += 2;
    if (!fmt) fmt = "";
    vsnprintf(buf, sizeof(buf), fmt, ap);
    buf[sizeof(buf) - 1] = '\0';
    n = strlen(buf);
    if (n && buf[n - 1] == '\n') kprintf("%s", buf);
    else kprintf("%s\n", buf);
}

void printk(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kmod_vprintk(fmt, ap);
    va_end(ap);
}

void _printk(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kmod_vprintk(fmt, ap);
    va_end(ap);
}

static void *kmod_linux_kmalloc(size_t size, unsigned int flags)
{
    (void)flags;
    return kmalloc(size);
}

static void *kmod_linux_kzalloc(size_t size, unsigned int flags)
{
    (void)flags;
    return kcalloc(1, size);
}

static void *kmod_linux_vmalloc(unsigned long size)
{
    return kmalloc((size_t)size);
}

static void kmod_linux_vfree(void *addr)
{
    kfree(addr);
}

/* Linux 6.6 defconfig with CONFIG_RETPOLINE emits this undefined symbol in
 * even a trivial module.  AxonOS does not use retpoline thunks in this ABI
 * profile, so a no-op satisfies the reference. */
static void kmod_x86_return_thunk(void) { }

/* CONFIG_FTRACE with -pg can emit __fentry__; no tracing is implemented. */
static void kmod_fentry(void) { }

#define KMOD_EXPORT(_name, _addr, _crc, _gpl) \
    { .name = (_name), .addr = (uint64_t)(uintptr_t)(_addr), .crc = (_crc), .gpl_only = (_gpl) }

/* CRC values are filled from a Linux 6.6 Module.symvers when available.  A
 * zero CRC means "name-only compatibility"; it never weakens a nonzero CRC
 * supplied by the module. */
static const kmod_export_t kmod_exports[] = {
#if defined(AUTOFS_CONTROL_DEVICE) && AUTOFS_CONTROL_DEVICE
    KMOD_EXPORT("axon_autofs_register", axon_autofs_register, 0, 1),
#endif
    KMOD_EXPORT("printk", printk, 0, 0),
    KMOD_EXPORT("_printk", _printk, 0, 0),
    KMOD_EXPORT("kmalloc", kmod_linux_kmalloc, 0, 0),
    KMOD_EXPORT("kzalloc", kmod_linux_kzalloc, 0, 0),
    KMOD_EXPORT("kfree", kfree, 0, 0),
    KMOD_EXPORT("vmalloc", kmod_linux_vmalloc, 0, 0),
    KMOD_EXPORT("vfree", kmod_linux_vfree, 0, 0),
    KMOD_EXPORT("memcpy", memcpy, 0, 0),
    KMOD_EXPORT("memmove", memmove, 0, 0),
    KMOD_EXPORT("memset", memset, 0, 0),
    KMOD_EXPORT("memcmp", memcmp, 0, 0),
    KMOD_EXPORT("strlen", strlen, 0, 0),
    KMOD_EXPORT("strnlen", strnlen, 0, 0),
    KMOD_EXPORT("strcmp", strcmp, 0, 0),
    KMOD_EXPORT("strncmp", strncmp, 0, 0),
    KMOD_EXPORT("strcpy", strcpy, 0, 0),
    KMOD_EXPORT("strncpy", strncpy, 0, 0),
    KMOD_EXPORT("snprintf", snprintf, 0, 0),
    KMOD_EXPORT("vsnprintf", vsnprintf, 0, 0),
    KMOD_EXPORT("__x86_return_thunk", kmod_x86_return_thunk, 0, 0),
    KMOD_EXPORT("__fentry__", kmod_fentry, 0, 0),
};

static const kmod_export_t *kmod_find_export(const char *name)
{
    if (!name || !*name) return NULL;
    for (size_t i = 0; i < sizeof(kmod_exports) / sizeof(kmod_exports[0]); i++)
        if (strcmp(kmod_exports[i].name, name) == 0) return &kmod_exports[i];
    return NULL;
}

static void kmod_read_shdr(const uint8_t *image, uint64_t off, kmod_elf_shdr_t *out)
{
    out->sh_name = rd32(image + off);
    out->sh_type = rd32(image + off + 4);
    out->sh_flags = rd64(image + off + 8);
    out->sh_addr = rd64(image + off + 16);
    out->sh_offset = rd64(image + off + 24);
    out->sh_size = rd64(image + off + 32);
    out->sh_link = rd32(image + off + 40);
    out->sh_info = rd32(image + off + 44);
    out->sh_addralign = rd64(image + off + 48);
    out->sh_entsize = rd64(image + off + 56);
}

static void kmod_read_sym(const uint8_t *image, kmod_elf_shdr_t *symtab,
                          uint32_t index, kmod_elf_sym_t *out)
{
    const uint8_t *p = image + symtab->sh_offset + (size_t)index * 24u;
    out->st_name = rd32(p);
    out->st_info = p[4];
    out->st_other = p[5];
    out->st_shndx = rd16(p + 6);
    out->st_value = rd64(p + 8);
    out->st_size = rd64(p + 16);
}

static const char *kmod_str(const uint8_t *image, const kmod_elf_shdr_t *strtab,
                            uint32_t offset)
{
    if (!strtab || offset >= strtab->sh_size) return "";
    return (const char *)(image + strtab->sh_offset + offset);
}

static const char *kmod_str_at(const uint8_t *image, const uint8_t *strtab,
                               uint64_t strtab_size, uint32_t offset)
{
    if (!strtab || offset >= strtab_size) return "";
    return (const char *)(strtab + offset);
}

static const char *kmod_section_name(const uint8_t *image,
                                     const kmod_elf_shdr_t *shstrtab,
                                     const kmod_elf_shdr_t *sh)
{
    return kmod_str(image, shstrtab, sh->sh_name);
}

static int kmod_parse_modinfo(const uint8_t *image, const kmod_elf_shdr_t *secs,
                              uint16_t shnum, const kmod_elf_shdr_t *shstrtab,
                              kmod_modinfo_t *info)
{
    memset(info, 0, sizeof(*info));
    for (uint16_t i = 0; i < shnum; i++) {
        if ((secs[i].sh_flags & KMOD_SHF_ALLOC) == 0) continue;
        if (strcmp(kmod_section_name(image, shstrtab, &secs[i]), ".modinfo") != 0) continue;
        const uint8_t *p = image + secs[i].sh_offset;
        uint64_t left = secs[i].sh_size;
        while (left > 0) {
            size_t n = strnlen((const char *)p, (size_t)left);
            if (n == left) return -ENOEXEC;
            const char *key = (const char *)p;
            const char *eq = NULL;
            for (size_t k = 0; k < n; k++) {
                if (key[k] == '=') { eq = key + k; break; }
            }
            if (eq) {
                size_t klen = (size_t)(eq - key);
                const char *val = eq + 1;
                if (klen == 8 && memcmp(key, "vermagic", 8) == 0) info->vermagic = val;
                else if (klen == 7 && memcmp(key, "license", 7) == 0) info->license = val;
                else if (klen == 7 && memcmp(key, "depends", 7) == 0) info->depends = val;
                else if (klen == 4 && memcmp(key, "name", 4) == 0) info->name = val;
                else if (klen == 4 && memcmp(key, "parm", 4) == 0) info->has_params = 1;
            }
            p += n + 1;
            left -= n + 1;
        }
        return 0;
    }
    return -ENOEXEC; /* .modinfo is mandatory for a loadable module */
}

static int kmod_vermagic_ok(const char *vermagic, const kmod_abi_profile_t *profile)
{
    const char *space;
    size_t prefix_len, flags_len;

    if (!vermagic) return 0;
    if (strncmp(vermagic, KMOD_VERMAGIC_PREFIX, 4) != 0) return 0;
    space = strchr(vermagic, ' ');
    if (!space) return 0;
    prefix_len = (size_t)(space - vermagic);
    /* Release prefix must be non-empty and look like 6.6.<something>. */
    if (prefix_len < 4) return 0;
    flags_len = strlen(profile->vermagic_flags);
    /* Linux same_magic() compares flags after the release; tolerate the
     * trailing space modpost emits. */
    while (space[0] == ' ') space++;
    if (strncmp(space, profile->vermagic_flags, flags_len) != 0) return 0;
    for (const char *p = space + flags_len; *p; p++)
        if (*p != ' ') return 0;
    return 1;
}

static int kmod_depends_ok(const char *depends)
{
    char name[KMOD_NAME_LEN];
    size_t n = 0;

    if (!depends || !*depends) return 1;
    for (const char *p = depends;; p++) {
        if (*p == ',' || *p == '\0') {
            if (n == 0) return 0;
            name[n] = '\0';
            int found = 0;
            for (kmod_module_t *m = kmod_modules; m; m = m->next) {
                if (m->state == KMOD_STATE_LIVE && strcmp(m->name, name) == 0) {
                    found = 1;
                    break;
                }
            }
            if (!found) return 0;
            n = 0;
            if (*p == '\0') break;
            continue;
        }
        if (n + 1 >= sizeof(name)) return 0;
        name[n++] = *p;
    }
    return 1;
}

static int kmod_find_version(const uint8_t *image, const kmod_elf_shdr_t *versions,
                             const char *name, uint64_t *crc)
{
    if (!versions || versions->sh_size < sizeof(kmod_version_info_t)) return 0;
    uint64_t count = versions->sh_size / sizeof(kmod_version_info_t);
    const uint8_t *p = image + versions->sh_offset;
    for (uint64_t j = 0; j < count; j++, p += sizeof(kmod_version_info_t)) {
        char symname[KMOD_NAME_LEN + 1];
        memcpy(symname, p + 8, KMOD_NAME_LEN);
        symname[KMOD_NAME_LEN] = '\0';
        if (strcmp(symname, name) == 0) {
            *crc = rd64(p);
            return 1;
        }
    }
    return 0;
}

static int kmod_symbol_addr(const kmod_elf_sym_t *sym, const char *name,
                            const kmod_elf_shdr_t *secs, const uint64_t *sec_addr,
                            uint16_t shnum,
                            const kmod_export_t **exp_out, uint64_t *out)
{
    if (sym->st_shndx == KMOD_SHN_UNDEF) {
        /* Linux explicitly ignores the GOT symbol on x86-64. */
        if (strcmp(name, "_GLOBAL_OFFSET_TABLE_") == 0) {
            *exp_out = NULL;
            *out = 0;
            return 0;
        }
        const kmod_export_t *exp = kmod_find_export(name);
        if (!exp) {
            if (KMOD_ELF64_ST_BIND(sym->st_info) == KMOD_STB_WEAK) {
                *exp_out = NULL;
                *out = 0;
                return 0;
            }
            return -ENOENT;
        }
        if (exp->gpl_only) {
            /* GPL enforcement is checked once per module in kmod_load(). */
        }
        *exp_out = exp;
        *out = exp->addr;
        return 0;
    }
    if (sym->st_shndx == KMOD_SHN_ABS) {
        *exp_out = NULL;
        *out = sym->st_value;
        return 0;
    }
    if (sym->st_shndx == KMOD_SHN_COMMON || sym->st_shndx >= KMOD_SHN_ABS ||
        sym->st_shndx >= shnum || sec_addr[sym->st_shndx] == 0)
        return -ENOSYS;
    if (sym->st_value > secs[sym->st_shndx].sh_size ||
        sym->st_size > secs[sym->st_shndx].sh_size - sym->st_value)
        return -ENOEXEC;
    *exp_out = NULL;
    *out = sec_addr[sym->st_shndx] + sym->st_value;
    return 0;
}

static int kmod_apply_relas(const uint8_t *image, const kmod_elf_shdr_t *secs,
                            uint16_t shnum, uint32_t symtab_idx,
                            kmod_elf_shdr_t *symtab, const uint8_t *strtab,
                            uint64_t strtab_size, const uint64_t *sec_addr,
                            const kmod_elf_shdr_t *versions, int gpl_module)
{
    for (uint16_t i = 0; i < shnum; i++) {
        const kmod_elf_shdr_t *rela = &secs[i];
        if (rela->sh_type != KMOD_SHT_RELA) continue;
        if (rela->sh_info == 0 || rela->sh_info >= shnum) continue;
        const kmod_elf_shdr_t *target = &secs[rela->sh_info];
        if ((target->sh_flags & KMOD_SHF_ALLOC) == 0) continue;
        if (rela->sh_link != symtab_idx) return -ENOEXEC;
        if (rela->sh_entsize != sizeof(kmod_elf_rela_t) ||
            rela->sh_size % sizeof(kmod_elf_rela_t) != 0) return -ENOEXEC;
        if (sec_addr[rela->sh_info] == 0) return -ENOEXEC;

        uint64_t count = rela->sh_size / sizeof(kmod_elf_rela_t);
        const uint8_t *rp = image + rela->sh_offset;
        for (uint64_t j = 0; j < count; j++, rp += sizeof(kmod_elf_rela_t)) {
            kmod_elf_rela_t r;
            r.r_offset = rd64(rp);
            r.r_info = rd64(rp + 8);
            r.r_addend = (int64_t)rd64(rp + 16);
            uint32_t si = KMOD_ELF64_R_SYM(r.r_info);
            uint32_t type = KMOD_ELF64_R_TYPE(r.r_info);
            if (si >= symtab->sh_size / 24u) return -ENOEXEC;
            kmod_elf_sym_t sym;
            kmod_read_sym(image, symtab, si, &sym);
            const char *name = kmod_str_at(image, strtab, strtab_size, sym.st_name);
            const kmod_export_t *exp = NULL;
            uint64_t s = 0;
            int rc = kmod_symbol_addr(&sym, name, secs, sec_addr, shnum, &exp, &s);
            if (rc != 0) return rc;
            if (exp && exp->gpl_only && !gpl_module) return -EPERM;

            if (versions && exp && exp->crc != 0) {
                uint64_t modcrc = 0;
                if (kmod_find_version(image, versions, name, &modcrc) &&
                    modcrc != 0 && modcrc != exp->crc)
                    return -ENOEXEC;
            }

            uint64_t p = sec_addr[rela->sh_info] + r.r_offset;
            uint64_t width = (type == KMOD_R_X86_64_64 || type == KMOD_R_X86_64_PC64) ? 8u : 4u;
            if (r.r_offset > target->sh_size || width > target->sh_size - r.r_offset)
                return -ENOEXEC;
            uint64_t value;
            switch (type) {
            case KMOD_R_X86_64_64:
                value = s + (uint64_t)r.r_addend;
                wr64((uint8_t *)(uintptr_t)p, value);
                break;
            case KMOD_R_X86_64_PC64:
                value = s + (uint64_t)r.r_addend - p;
                wr64((uint8_t *)(uintptr_t)p, value);
                break;
            case KMOD_R_X86_64_PC32:
            case KMOD_R_X86_64_PLT32: {
                int64_t v = (int64_t)s + r.r_addend - (int64_t)p;
                if (v > INT32_MAX || v < INT32_MIN) return -ERANGE;
                wr32((uint8_t *)(uintptr_t)p, (uint32_t)(int32_t)v);
                break;
            }
            case KMOD_R_X86_64_32S: {
                int64_t v = (int64_t)s + r.r_addend;
                if (v > INT32_MAX || v < INT32_MIN) return -ERANGE;
                wr32((uint8_t *)(uintptr_t)p, (uint32_t)(int32_t)v);
                break;
            }
            case KMOD_R_X86_64_32: {
                uint64_t v = s + (uint64_t)r.r_addend;
                if (v > UINT32_MAX) return -ERANGE;
                wr32((uint8_t *)(uintptr_t)p, (uint32_t)v);
                break;
            }
            default:
                return -ENOSYS; /* fail closed on unsupported relocation */
            }
        }
    }
    return 0;
}


static void kmod_basename(const char *src, char *dst, size_t dstsz)
{
    const char *base = src ? src : "module";
    const char *slash = strrchr(base, '/');
    if (slash) base = slash + 1;
    size_t n = strlen(base);
    if (n >= dstsz) n = dstsz - 1;
    memcpy(dst, base, n);
    dst[n] = '\0';
    if (n > 3 && strcmp(dst + n - 3, ".ko") == 0) dst[n - 3] = '\0';
}

static int kmod_gpl_compatible(const char *license)
{
    if (!license) return 0;
    return strcmp(license, "GPL") == 0 || strcmp(license, "GPL v2") == 0 ||
           strstr(license, "GPL") != NULL;
}

static int kmod_executable_address(uint64_t address, const kmod_elf_shdr_t *secs,
                                   const uint64_t *sec_addr, uint16_t shnum)
{
    for (uint16_t i = 0; i < shnum; i++) {
        if ((secs[i].sh_flags & (KMOD_SHF_ALLOC | KMOD_SHF_EXECINSTR)) !=
            (KMOD_SHF_ALLOC | KMOD_SHF_EXECINSTR) || !sec_addr[i])
            continue;
        if (address >= sec_addr[i] && address - sec_addr[i] < secs[i].sh_size)
            return 1;
    }
    return 0;
}

int kmod_load(const void *image_ptr, size_t len, const char *name, const char *args)
{
    const uint8_t *image = (const uint8_t *)image_ptr;
    uint8_t *payload = NULL;
    uint64_t *sec_addr = NULL;
    kmod_elf_shdr_t *secs = NULL;
    kmod_module_t *mod = NULL;
    kmod_modinfo_t info;
    uint16_t shnum, shstrndx;
    uint64_t shoff;
    uint16_t e_type, e_machine, shentsize;
    uint32_t symtab_idx = UINT32_MAX;
    uint16_t this_module_idx = UINT16_MAX;
    uint16_t versions_idx = UINT16_MAX;
    kmod_elf_shdr_t *symtab = NULL;
    const uint8_t *strtab = NULL;
    uint64_t strtab_size = 0;
    /* Reserve offset zero as the marker for an absent section. */
    uint64_t total = 16;
    uint64_t init_addr = 0, exit_addr = 0;
    char modname[KMOD_NAME_LEN];
    int rc = -EINVAL;
    int gpl;
    const kmod_abi_profile_t *profile = &kmod_abi_linux66;

    if (!image || len < 64 || len > KMOD_MAX_IMAGE_SIZE) return -EINVAL;
    if (args && args[0]) return -EOPNOTSUPP; /* module parameters are not parsed yet */
    if (image[EI_MAG0] != 0x7f || image[1] != 'E' || image[2] != 'L' || image[3] != 'F') return -ENOEXEC;
    if (image[4] != KMOD_ELFCLASS64 || image[5] != KMOD_ELFDATA2LSB || image[6] != KMOD_EV_CURRENT) return -ENOEXEC;
    e_type = rd16(image + 16);
    e_machine = rd16(image + 18);
    shoff = rd64(image + 40);
    shentsize = rd16(image + 58);
    shnum = rd16(image + 60);
    shstrndx = rd16(image + 62);
    if (e_type != KMOD_ET_REL || e_machine != KMOD_EM_X86_64) return -ENOEXEC;
    if (shentsize != sizeof(kmod_elf_shdr_t) || shnum == 0 || shnum > KMOD_MAX_SECTIONS ||
        shstrndx == 0 || shstrndx >= shnum) return -ENOEXEC;
    if (!range_ok(len, shoff, (uint64_t)shnum * shentsize)) return -ENOEXEC;

    secs = kcalloc(shnum, sizeof(*secs));
    sec_addr = kcalloc(shnum, sizeof(*sec_addr));
    if (!secs || !sec_addr) { rc = -ENOMEM; goto out; }
    for (uint16_t i = 0; i < shnum; i++) kmod_read_shdr(image, shoff + (uint64_t)i * shentsize, &secs[i]);
    if (secs[shstrndx].sh_type != KMOD_SHT_STRTAB ||
        !range_ok(len, secs[shstrndx].sh_offset, secs[shstrndx].sh_size)) { rc = -ENOEXEC; goto out; }
    if (!secs[shstrndx].sh_size ||
        image[secs[shstrndx].sh_offset] != 0 ||
        image[secs[shstrndx].sh_offset + secs[shstrndx].sh_size - 1] != 0)
        { rc = -ENOEXEC; goto out; }

    for (uint16_t i = 0; i < shnum; i++) {
        kmod_elf_shdr_t *sh = &secs[i];
        if (sh->sh_name >= secs[shstrndx].sh_size) { rc = -ENOEXEC; goto out; }
        if (sh->sh_type == KMOD_SHT_SYMTAB) {
            if (symtab_idx != UINT32_MAX) { rc = -ENOEXEC; goto out; }
            symtab_idx = i;
        }
        if (strcmp(kmod_section_name(image, &secs[shstrndx], sh), KMOD_THIS_MODULE_SECTION) == 0) {
            if (this_module_idx != UINT16_MAX) { rc = -ENOEXEC; goto out; }
            this_module_idx = i;
        }
        if (strcmp(kmod_section_name(image, &secs[shstrndx], sh), "__versions") == 0) {
            if (versions_idx != UINT16_MAX) { rc = -ENOEXEC; goto out; }
            versions_idx = i;
        }
        if (strcmp(kmod_section_name(image, &secs[shstrndx], sh), "__param") == 0 &&
            sh->sh_size != 0) { rc = -EOPNOTSUPP; goto out; }
        if (sh->sh_type != KMOD_SHT_NOBITS && sh->sh_type != KMOD_SHT_NULL &&
            !range_ok(len, sh->sh_offset, sh->sh_size)) { rc = -ENOEXEC; goto out; }
    }
    if (symtab_idx == UINT32_MAX || this_module_idx == UINT16_MAX) { rc = -ENOEXEC; goto out; }
    symtab = &secs[symtab_idx];
    if (symtab->sh_entsize != 24 || symtab->sh_size % 24 != 0 ||
        symtab->sh_size / 24 > KMOD_MAX_SYMBOLS || symtab->sh_link >= shnum)
        { rc = -ENOEXEC; goto out; }
    if (secs[symtab->sh_link].sh_type != KMOD_SHT_STRTAB ||
        !range_ok(len, secs[symtab->sh_link].sh_offset, secs[symtab->sh_link].sh_size))
        { rc = -ENOEXEC; goto out; }
    strtab = image + secs[symtab->sh_link].sh_offset;
    strtab_size = secs[symtab->sh_link].sh_size;
    if (!strtab_size || strtab[0] != 0 || strtab[strtab_size - 1] != 0)
        { rc = -ENOEXEC; goto out; }
    for (uint64_t i = 0; i < symtab->sh_size / 24u; i++) {
        kmod_elf_sym_t sym;
        kmod_read_sym(image, symtab, (uint32_t)i, &sym);
        if (sym.st_name >= strtab_size) { rc = -ENOEXEC; goto out; }
    }
    if (secs[this_module_idx].sh_size != profile->module_size ||
        !(secs[this_module_idx].sh_flags & KMOD_SHF_ALLOC) ||
        secs[this_module_idx].sh_type != KMOD_SHT_PROGBITS) {
        kprintf("kmod: unsupported struct module layout (%llu bytes, expected %u)\n",
                (unsigned long long)secs[this_module_idx].sh_size, profile->module_size);
        rc = -ENOEXEC;
        goto out;
    }

    rc = kmod_parse_modinfo(image, secs, shnum, &secs[shstrndx], &info);
    if (rc != 0) goto out;
    if (!kmod_vermagic_ok(info.vermagic, profile)) { rc = -ENOEXEC; goto out; }
    if (info.has_params) {
        kprintf("kmod: module parameters are not supported yet\n");
        rc = -EOPNOTSUPP;
        goto out;
    }
    if (versions_idx != UINT16_MAX && secs[versions_idx].sh_size > 0) {
        /* Loading CONFIG_MODVERSIONS modules without the real 6.6 CRC table
         * would be fail-open.  Reject until a generated symvers profile exists. */
        kprintf("kmod: CONFIG_MODVERSIONS modules require a generated CRC table\n");
        rc = -EOPNOTSUPP;
        goto out;
    }
    gpl = kmod_gpl_compatible(info.license);
    acquire(&kmod_lock);
    int deps_ok = kmod_depends_ok(info.depends);
    release(&kmod_lock);
    if (!deps_ok) { rc = -ENOENT; goto out; }

    if (name && *name) kmod_basename(name, modname, sizeof(modname));
    else if (info.name && *info.name) kmod_basename(info.name, modname, sizeof(modname));
    else kmod_basename("module", modname, sizeof(modname));
    if (!modname[0]) { rc = -ENOEXEC; goto out; }

    /* One contiguous identity-mapped RW payload.  Linux module code is
     * supervisor-only and the current kernel identity map is executable. */
    for (uint16_t i = 0; i < shnum; i++) {
        kmod_elf_shdr_t *sh = &secs[i];
        if ((sh->sh_flags & KMOD_SHF_ALLOC) == 0 || sh->sh_size == 0) continue;
        uint64_t align = sh->sh_addralign ? sh->sh_addralign : 1;
        if (align > PAGE_SIZE_4K || (align & (align - 1))) { rc = -ENOEXEC; goto out; }
        total = (total + align - 1) & ~(align - 1);
        if (total > KMOD_MAX_IMAGE_SIZE || sh->sh_size > KMOD_MAX_IMAGE_SIZE - total)
            { rc = -ENOMEM; goto out; }
        sec_addr[i] = total;
        total += sh->sh_size;
    }
    if (total == 0 || total > KMOD_MAX_IMAGE_SIZE) { rc = -ENOMEM; goto out; }
    payload = (uint8_t *)kmalloc((size_t)total);
    if (!payload) { rc = -ENOMEM; goto out; }
    memset(payload, 0, (size_t)total);
    for (uint16_t i = 0; i < shnum; i++) {
        kmod_elf_shdr_t *sh = &secs[i];
        if (sec_addr[i] == 0) continue;
        uint8_t *dst = payload + sec_addr[i];
        if (sh->sh_type == KMOD_SHT_NOBITS) memset(dst, 0, (size_t)sh->sh_size);
        else memcpy(dst, image + sh->sh_offset, (size_t)sh->sh_size);
    }
    for (uint16_t i = 0; i < shnum; i++)
        if (sec_addr[i]) sec_addr[i] += (uint64_t)(uintptr_t)payload;

    rc = kmod_apply_relas(image, secs, shnum, symtab_idx, symtab, strtab,
                          strtab_size, sec_addr,
                          versions_idx == UINT16_MAX ? NULL : &secs[versions_idx], gpl);
    if (rc != 0) goto out;

    uint64_t this_module = sec_addr[this_module_idx];
    wr32((uint8_t *)(uintptr_t)(this_module + profile->state_offset), KMOD_STATE_COMING);
    wr64((uint8_t *)(uintptr_t)(this_module + profile->list_offset),
         this_module + profile->list_offset);
    wr64((uint8_t *)(uintptr_t)(this_module + profile->list_offset + 8),
         this_module + profile->list_offset);
    char *name_dst = (char *)(uintptr_t)(this_module + profile->name_offset);
    memset(name_dst, 0, profile->name_len);
    strncpy(name_dst, modname, profile->name_len - 1);

    /* Linux resolves init/exit through struct module fields written by
     * modpost, not by looking up the alias symbols in the symbol table. */
    init_addr = rd64((const uint8_t *)(uintptr_t)(this_module + profile->init_offset));
    exit_addr = rd64((const uint8_t *)(uintptr_t)(this_module + profile->exit_offset));
    if (!kmod_executable_address(init_addr, secs, sec_addr, shnum) ||
        (exit_addr && !kmod_executable_address(exit_addr, secs, sec_addr, shnum))) {
        kprintf("kmod: %s has invalid init/exit pointer\n", modname);
        rc = -ENOEXEC;
        goto out;
    }

    mod = kcalloc(1, sizeof(*mod));
    if (!mod) { rc = -ENOMEM; goto out; }
    memcpy(mod->name, modname, strlen(modname) + 1);
    mod->base = payload;
    mod->size = (size_t)total;
    mod->this_module = this_module;
    mod->exit = exit_addr ? (void (*)(void))(uintptr_t)exit_addr : NULL;
    mod->state = KMOD_STATE_COMING;
    mod->taint = gpl ? 0 : 1; /* 'PO' for proprietary modules */
    acquire(&kmod_lock);
    for (kmod_module_t *m = kmod_modules; m; m = m->next) {
        if (strcmp(m->name, mod->name) == 0) { release(&kmod_lock); rc = -EEXIST; goto out; }
    }
    mod->next = kmod_modules;
    kmod_modules = mod;
    release(&kmod_lock);

    int (*init_fn)(void) = (int (*)(void))(uintptr_t)init_addr;
    int init_rc = init_fn();
    if (init_rc < 0) {
        acquire(&kmod_lock);
        mod->state = KMOD_STATE_UNFORMED;
        release(&kmod_lock);
        wr32((uint8_t *)(uintptr_t)(this_module + profile->state_offset),
             KMOD_STATE_UNFORMED);
        kprintf("kmod: %s init failed: %d\n", mod->name, init_rc);
        /* Failed init must unwind its own registrations, as with Linux.
         * Remove the failed module and release the loader allocations. */
        rc = init_rc;
        goto out;
    }
    acquire(&kmod_lock);
    mod->state = KMOD_STATE_LIVE;
    release(&kmod_lock);
    wr32((uint8_t *)(uintptr_t)(this_module + profile->state_offset),
         KMOD_STATE_LIVE);
    kprintf("kmod: loaded %s (%llu bytes)\n", mod->name, (unsigned long long)total);
    payload = NULL; /* owned by mod */
    mod = NULL;
    rc = 0;

out:
    if (rc != 0 && mod) {
        acquire(&kmod_lock);
        kmod_module_t **link = &kmod_modules;
        while (*link && *link != mod) link = &(*link)->next;
        if (*link == mod) *link = mod->next;
        release(&kmod_lock);
        kfree(mod);
    }
    if (payload) kfree(payload);
    if (secs) kfree(secs);
    if (sec_addr) kfree(sec_addr);
    return rc;
}

int kmod_load_file(struct fs_file *file, const char *args)
{
    uint8_t *buf = NULL;
    size_t cap = 64 * 1024, len = 0;
    char name[KMOD_NAME_LEN];
    int rc;

    if (!file) return -EINVAL;
    kmod_basename(file->path ? file->path : "module", name, sizeof(name));
    buf = kmalloc(cap);
    if (!buf) return -ENOMEM;
    for (;;) {
        if (len == cap) {
            size_t next = cap * 2;
            uint8_t *tmp;
            if (next > KMOD_MAX_IMAGE_SIZE) next = KMOD_MAX_IMAGE_SIZE;
            if (next == cap) { rc = -ENOMEM; goto out; }
            tmp = krealloc(buf, next);
            if (!tmp) { rc = -ENOMEM; goto out; }
            buf = tmp;
            cap = next;
        }
        ssize_t n = fs_read(file, buf + len, cap - len, len);
        if (n < 0) { rc = -EIO; goto out; }
        if (n == 0) break;
        len += (size_t)n;
    }
    rc = kmod_load(buf, len, name, args);
out:
    if (buf) kfree(buf);
    return rc;
}

/* Module registrations, active callbacks and dependencies are not yet
 * tracked. Never free executable memory while it might still be referenced. */
int kmod_unload(const char *name, unsigned int flags)
{
    int rc = -ENOENT;

    if (!name || !*name || flags != 0) return -EINVAL;
    acquire(&kmod_lock);
    for (kmod_module_t *m = kmod_modules; m; m = m->next) {
        if (strcmp(m->name, name) == 0) {
            rc = m->state == KMOD_STATE_LIVE ? -EOPNOTSUPP : -EBUSY;
            break;
        }
    }
    release(&kmod_lock);
    return rc;
}

size_t kmod_show_modules(char *buf, size_t size)
{
    size_t used = 0;

    if (!buf || size == 0) return 0;
    buf[0] = '\0';
    acquire(&kmod_lock);
    for (kmod_module_t *m = kmod_modules; m; m = m->next) {
        const char *state = m->state == KMOD_STATE_LIVE ? "Live" :
                            m->state == KMOD_STATE_COMING ? "Coming" :
                            m->state == KMOD_STATE_GOING ? "Going" : "Unformed";
        int wr = snprintf(buf + used, size - used,
                          "%-24s %8llu 0 - %s 0x%016llx%s\n",
                          m->name, (unsigned long long)m->size, state,
                          (unsigned long long)m->this_module,
                          m->taint ? " (PO)" : "");
        if (wr <= 0) break;
        if ((size_t)wr >= size - used) { used = size - 1; break; }
        used += (size_t)wr;
    }
    release(&kmod_lock);
    return used;
}

void kmod_boot_load(void)
{
    char buf[4096];
    struct fs_file *list = fs_open("/etc/modules");
    ssize_t n;

    if (!list) return;
    n = fs_read(list, buf, sizeof(buf) - 1, 0);
    fs_file_free(list);
    if (n <= 0) return;
    buf[n] = '\0';

    char *p = buf;
    while (*p) {
        char *end = strchr(p, '\n');
        if (end) *end = '\0';
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        char *tail = p + strlen(p);
        while (tail > p && (tail[-1] == ' ' || tail[-1] == '\t' || tail[-1] == '\r')) *--tail = '\0';
        if (*p && *p != '#') {
            char path[288];
            if (p[0] == '/') snprintf(path, sizeof(path), "%s", p);
            else snprintf(path, sizeof(path), "/lib/modules/%s.ko", p);
            struct fs_file *file = fs_open(path);
            if (!file) kprintf("kmod: boot load %s: file not found\n", path);
            else {
                int rc = kmod_load_file(file, NULL);
                if (rc != 0) kprintf("kmod: boot load %s failed: %d\n", path, rc);
                fs_file_free(file);
            }
        }
        if (!end) break;
        p = end + 1;
    }
}

int kmod_init(void)
{
    kprintf("kmod: Linux %s module ABI ready\n", KMOD_VERMAGIC_PREFIX "x");
    kmod_boot_load();
    return 0;
}
