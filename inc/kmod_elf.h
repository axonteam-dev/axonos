#pragma once

/* ELF64 definitions needed by the Linux module loader.  Kept separate from
 * inc/elf.h so the userspace ET_EXEC/ET_DYN loader is not disturbed. */
#include <stdint.h>

#define KMOD_ELFCLASS64   2
#define KMOD_ELFDATA2LSB  1
#define KMOD_EV_CURRENT   1
#define KMOD_ET_REL       1
#define KMOD_EM_X86_64    62

#define KMOD_SHT_NULL     0
#define KMOD_SHT_PROGBITS 1
#define KMOD_SHT_SYMTAB   2
#define KMOD_SHT_STRTAB   3
#define KMOD_SHT_RELA     4
#define KMOD_SHT_NOBITS   8

#define KMOD_SHF_WRITE    (1ULL << 0)
#define KMOD_SHF_ALLOC    (1ULL << 1)
#define KMOD_SHF_EXECINSTR (1ULL << 2)

#define KMOD_SHN_UNDEF    0
#define KMOD_SHN_ABS      0xfff1u
#define KMOD_SHN_COMMON   0xfff2u
#define KMOD_SHN_XINDEX   0xffffu

#define KMOD_STB_LOCAL    0
#define KMOD_STB_GLOBAL   1
#define KMOD_STB_WEAK     2
#define KMOD_STT_NOTYPE   0
#define KMOD_STT_OBJECT   1
#define KMOD_STT_FUNC     2
#define KMOD_STT_SECTION  3

#define KMOD_R_X86_64_64   1
#define KMOD_R_X86_64_PC32 2
#define KMOD_R_X86_64_32   10
#define KMOD_R_X86_64_32S  11
#define KMOD_R_X86_64_PC64 24
#define KMOD_R_X86_64_PLT32 4

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} kmod_elf_shdr_t;

typedef struct {
    uint32_t st_name;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} kmod_elf_sym_t;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t r_addend;
} kmod_elf_rela_t;

#define KMOD_ELF64_R_SYM(i)  ((uint32_t)((i) >> 32))
#define KMOD_ELF64_R_TYPE(i) ((uint32_t)((i) & 0xffffffffu))
#define KMOD_ELF64_ST_BIND(i) ((uint8_t)((i) >> 4))
#define KMOD_ELF64_ST_TYPE(i) ((uint8_t)((i) & 0x0fu))

/* Linux CONFIG_MODVERSIONS entry in .versions. */
typedef struct {
    uint64_t crc;
    char name[56];
} kmod_version_info_t;

/* Linux 6.6 LTS x86-64 struct module ABI profile.  This is one immutable
 * profile: a .ko compiled with a different layout is rejected, not guessed. */
#define KMOD_LINUX66_MODULE_SIZE      1152u
#define KMOD_THIS_MODULE_STATE_OFFSET 0x000u
#define KMOD_THIS_MODULE_LIST_OFFSET  0x008u
#define KMOD_THIS_MODULE_NAME_OFFSET  0x018u
#define KMOD_THIS_MODULE_INIT_OFFSET  0x138u
#define KMOD_THIS_MODULE_EXIT_OFFSET  0x470u
#define KMOD_THIS_MODULE_NAME_LEN     56u
#define KMOD_LINUX66_VERMAGIC_FLAGS   "SMP preempt mod_unload"

enum kmod_module_state {
    KMOD_STATE_LIVE = 0,
    KMOD_STATE_COMING = 1,
    KMOD_STATE_GOING = 2,
    KMOD_STATE_UNFORMED = 3,
};
