#include <stdint.h>
#include <stddef.h>
#include <bootmem.h>
#include <bootparam.h>

extern const unsigned char _binary_build_payload_lz4_start[];
extern const unsigned char _binary_build_payload_lz4_end[];
extern const uint8_t _end[]; /* end of the live compressed stub, including BSS */
extern uint32_t legacy_vga_enabled;

typedef struct __attribute__((packed)) {
        unsigned char e_ident[16];
        uint16_t e_type;
        uint16_t e_machine;
        uint32_t e_version;
        uint64_t e_entry;
        uint64_t e_phoff;
        uint64_t e_shoff;
        uint32_t e_flags;
        uint16_t e_ehsize;
        uint16_t e_phentsize;
        uint16_t e_phnum;
        uint16_t e_shentsize;
        uint16_t e_shnum;
        uint16_t e_shstrndx;
} elf64_ehdr_t;

typedef struct __attribute__((packed)) {
        uint32_t p_type;
        uint32_t p_flags;
        uint64_t p_offset;
        uint64_t p_vaddr;
        uint64_t p_paddr;
        uint64_t p_filesz;
        uint64_t p_memsz;
        uint64_t p_align;
} elf64_phdr_t;

enum {
        PT_LOAD = 1,
        LZ4F_MAGIC = 0x184D2204u
};

static uint8_t linux_boot_params_copy[LINUX_BOOTPARAM_MIN_SIZE]
        __attribute__((aligned(4096)));
static char linux_cmdline_copy[2048] __attribute__((aligned(16)));
static struct bootmem linux_boot_map;

/*
 * Scratch for LZ4 output. Keep this window SMALL: a 128MiB arena at 0x05000000
 * used to overwrite the initrd loaded by GRUB in the same range, so the later
 * initfs relocation copied ELF/.text garbage instead of SquashFS/cpio.
 * Payload ELF is ~2MiB; 16MiB is plenty.
 */
#define KZIP_DECOMP_PHYS 0x05000000u
#define KZIP_DECOMP_CAP  (16u * 1024u * 1024u)

static void boot_line(const char *s);
static uint32_t rd32(const uint8_t *p);
static uint64_t rd64(const uint8_t *p);
__attribute__((noreturn)) static void panic_msg(const char *msg);

static void *memcpy_local(void *dst, const void *src, size_t n) {
        uint8_t *d = (uint8_t *)dst;
        const uint8_t *s = (const uint8_t *)src;
        for (size_t i = 0; i < n; i++) d[i] = s[i];
        return dst;
}

static void *memmove_local(void *dst, const void *src, size_t n) {
        uint8_t *d = (uint8_t *)dst;
        const uint8_t *s = (const uint8_t *)src;
        if (d == s || n == 0) return dst;
        if (d < s) {
                for (size_t i = 0; i < n; i++) d[i] = s[i];
        } else {
                for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
        }
        return dst;
}

static void *memset_local(void *dst, int c, size_t n) {
        uint8_t *d = (uint8_t *)dst;
        for (size_t i = 0; i < n; i++) d[i] = (uint8_t)c;
        return dst;
}

static void boot_hex32(uint32_t v) {
        static const char *hex = "0123456789abcdef";
        char buf[11];
        buf[0] = '0'; buf[1] = 'x';
        for (int i = 0; i < 8; i++)
                buf[2 + i] = hex[(v >> (28 - 4 * i)) & 0xFu];
        buf[10] = '\0';
        boot_line(buf);
}

static int looks_hsqs(const uint8_t *p, size_t n) {
        return n >= 4 && p[0] == 'h' && p[1] == 's' && p[2] == 'q' && p[3] == 's';
}

static int looks_cpio_newc(const uint8_t *p, size_t n) {
        return n >= 6 && p[0] == '0' && p[1] == '7' && p[2] == '0' &&
               p[3] == '7' && p[4] == '0' && (p[5] == '1' || p[5] == '2');
}

/* Exclude firmware reservations, framebuffer, other modules, copied tags and
 * the live decompressor. The selected module may overlap its destination:
 * memmove handles that case and its old interval can be reused. */
static void wr32(uint8_t *p, uint32_t value)
{
        for (unsigned i = 0; i < 4; i++)
                p[i] = (uint8_t)(value >> (i * 8));
}

static void reserve_live_range(uint64_t start, uint64_t size)
{
        if (!size)
                return;
        if (size > UINT64_MAX - start ||
            bootmem_reserve(&linux_boot_map, start, start + size) != 0)
                panic_msg("KZIP: invalid live boot range");
}

static uint64_t preserve_linux_bootparams(uint64_t phys)
{
        const uint8_t *source = (const uint8_t *)(uintptr_t)phys;
        uint8_t *params = linux_boot_params_copy;
        uint32_t cmdline_phys;
        size_t cmdline_len = 0;
        uint64_t rd_start, rd_size, rd_end, park;
        uint64_t fb_start = 0, fb_size = 0;
        uint32_t efi_map, efi_map_size;

        if (!phys || phys > 0xfffff000ULL)
                panic_msg("KZIP: invalid Linux boot_params");
        memcpy_local(params, source, LINUX_BOOTPARAM_MIN_SIZE);
        if (rd32(params + LINUX_BOOTPARAM_OFF_HDR_MAGIC) != LINUX_BOOTPARAM_HEADER_MAGIC)
                panic_msg("KZIP: Linux boot_params has no HdrS");
        if (rd32(params + LINUX_BOOTPARAM_OFF_EXT_CMDLINE) != 0 ||
            rd64(params + 0x250) != 0)
                panic_msg("KZIP: unsupported extended cmdline/setup_data");

        cmdline_phys = rd32(params + LINUX_BOOTPARAM_OFF_CMDLINE);
        if (!cmdline_phys || cmdline_phys > 0xfffff800u)
                panic_msg("KZIP: invalid Linux command line pointer");
        const char *cmdline = (const char *)(uintptr_t)cmdline_phys;
        while (cmdline_len < sizeof(linux_cmdline_copy) - 1 && cmdline[cmdline_len])
                cmdline_len++;
        if (cmdline_len == sizeof(linux_cmdline_copy) - 1)
                panic_msg("KZIP: Linux command line is too long");
        memcpy_local(linux_cmdline_copy, cmdline, cmdline_len + 1);
        wr32(params + LINUX_BOOTPARAM_OFF_CMDLINE,
             (uint32_t)(uintptr_t)linux_cmdline_copy);

        rd_start = (uint64_t)rd32(params + LINUX_BOOTPARAM_OFF_RAMDISK_IMG) |
                   ((uint64_t)rd32(params + LINUX_BOOTPARAM_OFF_EXT_RD_IMG) << 32);
        rd_size = (uint64_t)rd32(params + LINUX_BOOTPARAM_OFF_RAMDISK_SZ) |
                  ((uint64_t)rd32(params + LINUX_BOOTPARAM_OFF_EXT_RD_SZ) << 32);
        if (!rd_start || !rd_size || rd_size > AXON_INITRD_SIZE_MAX ||
            rd_size > UINT64_MAX - rd_start)
                panic_msg("KZIP: invalid Linux initrd range");
        rd_end = rd_start + rd_size;
        if (rd_end > 0x100000000ULL)
                panic_msg("KZIP: initrd exceeds the identity map");

        if (bootmem_from_linux_e820(&linux_boot_map, params, sizeof(linux_boot_params_copy),
                                    0x100000000ULL) != 0 ||
            bootmem_reserve(&linux_boot_map, 0, (uintptr_t)_end) != 0 ||
            !bootmem_is_free(&linux_boot_map, rd_start, rd_end))
                panic_msg("KZIP: invalid Linux E820/initrd map");
        reserve_live_range(phys, LINUX_BOOTPARAM_MIN_SIZE);
        reserve_live_range(cmdline_phys, cmdline_len + 1);
        reserve_live_range(rd_start, rd_size);

        efi_map = rd32(params + 0x1d0);
        efi_map_size = rd32(params + 0x1d4);
        if (efi_map_size) {
                if (!efi_map || efi_map_size > 0x100000u)
                        panic_msg("KZIP: invalid EFI memory map");
                reserve_live_range(efi_map, efi_map_size);
        }
        if (params[0x0f] == 0x70) {
                fb_start = rd32(params + 0x18);
                if (rd32(params + 0x36) & 2u)
                        fb_start |= (uint64_t)rd32(params + 0x3a) << 32;
                fb_size = rd32(params + 0x1c);
                if (!fb_size)
                        fb_size = (uint64_t)rd32(params + 0x24) * rd32(params + 0x14);
                if (!fb_start || !fb_size || fb_size > UINT64_MAX - fb_start)
                        panic_msg("KZIP: invalid Linux framebuffer range");
                reserve_live_range(fb_start, fb_size);
        } else {
                reserve_live_range(0xb8000, 4000);
        }

        if (bootmem_find_topdown(&linux_boot_map, rd_size, 0x200000ULL,
                                 0x10000000ULL, 0x100000000ULL,
                                 0x1000000ULL, &park) != 0 ||
            park > UINT32_MAX || rd_size > 0x100000000ULL - park ||
            (fb_size && park < fb_start + fb_size && fb_start < park + rd_size))
                panic_msg("KZIP: no safe Linux initrd parking range");
        if (park != rd_start) {
                boot_line("KZIP: parking Linux initrd -> ");
                boot_hex32((uint32_t)park);
                boot_line("\n");
                memmove_local((void *)(uintptr_t)park, (const void *)(uintptr_t)rd_start,
                              (size_t)rd_size);
                rd_start = park;
                wr32(params + LINUX_BOOTPARAM_OFF_RAMDISK_IMG, (uint32_t)rd_start);
                wr32(params + LINUX_BOOTPARAM_OFF_EXT_RD_IMG, (uint32_t)(rd_start >> 32));
        }
        const uint8_t *initrd = (const uint8_t *)(uintptr_t)rd_start;
        if (!looks_hsqs(initrd, (size_t)rd_size) &&
            !looks_cpio_newc(initrd, (size_t)rd_size))
                panic_msg("KZIP: Linux initrd magic missing");
        boot_line("KZIP: Linux initrd ready\n");
        return (uint64_t)(uintptr_t)params;
}

enum {
        VGA_COLS = 80,
        VGA_ROWS = 25,
        VGA_ATTR = 0x07
};

static uint16_t g_vga_col = 0;
static uint16_t g_vga_row = 2;

static inline void io_out8(uint16_t port, uint8_t val) {
        __asm__ volatile("outb %0, %1" :: "a"(val), "Nd"(port));
}

static inline uint8_t io_in8(uint16_t port) {
        uint8_t v;
        __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
        return v;
}

static uint16_t vga_hw_get_cursor_cell(void) {
        io_out8(0x3D4, 14);
        uint16_t hi = (uint16_t)io_in8(0x3D5);
        io_out8(0x3D4, 15);
        uint16_t lo = (uint16_t)io_in8(0x3D5);
        return (uint16_t)((hi << 8) | lo);
}

static void vga_hw_set_cursor_cell(uint16_t cell) {
        io_out8(0x3D4, 14);
        io_out8(0x3D5, (uint8_t)(cell >> 8));
        io_out8(0x3D4, 15);
        io_out8(0x3D5, (uint8_t)(cell & 0xFF));
}

static void vga_cursor_sync_hw(void) {
        uint16_t cell = (uint16_t)(g_vga_row * VGA_COLS + g_vga_col);
        vga_hw_set_cursor_cell(cell);
}

static void vga_cursor_init(void) {
        uint16_t cell = vga_hw_get_cursor_cell();
        uint16_t row = (uint16_t)(cell / VGA_COLS);
        uint16_t col = (uint16_t)(cell % VGA_COLS);
        if (row >= VGA_ROWS) {
                g_vga_row = 2;
                g_vga_col = 0;
        } else {
                g_vga_row = row;
                g_vga_col = col;
                if (g_vga_row < 2) g_vga_row = 2;
        }
        vga_cursor_sync_hw();
}

static void vga_scroll_up_one(void) {
        volatile uint8_t *vga = (volatile uint8_t *)(uintptr_t)0xB8000;
        size_t row_bytes = VGA_COLS * 2;
        for (size_t r = 1; r < VGA_ROWS; r++) {
                for (size_t i = 0; i < row_bytes; i++) {
                        vga[(r - 1) * row_bytes + i] = vga[r * row_bytes + i];
                }
        }
        size_t base = (VGA_ROWS - 1) * row_bytes;
        for (size_t c = 0; c < VGA_COLS; c++) {
                vga[base + c * 2] = ' ';
                vga[base + c * 2 + 1] = VGA_ATTR;
        }
        g_vga_row = VGA_ROWS - 1;
        g_vga_col = 0;
        vga_cursor_sync_hw();
}

static void vga_cursor_newline(void) {
        g_vga_col = 0;
        g_vga_row++;
        if (g_vga_row >= VGA_ROWS) vga_scroll_up_one();
        vga_cursor_sync_hw();
}

static void vga_putc(char ch) {
        volatile uint8_t *vga = (volatile uint8_t *)(uintptr_t)0xB8000;
        if (ch == '\n') {
                vga_cursor_newline();
                return;
        }
        if (ch == '\r') {
                g_vga_col = 0;
                vga_cursor_sync_hw();
                return;
        }
        if (ch == '\t') {
                uint16_t next = (uint16_t)((g_vga_col + 8) & ~7u);
                if (next >= VGA_COLS) {
                        vga_cursor_newline();
                } else {
                        g_vga_col = next;
                        vga_cursor_sync_hw();
                }
                return;
        }
        if (ch == '\b') {
                if (g_vga_col > 0) g_vga_col--;
                size_t idxb = (size_t)(g_vga_row * VGA_COLS + g_vga_col) * 2;
                vga[idxb] = ' ';
                vga[idxb + 1] = VGA_ATTR;
                vga_cursor_sync_hw();
                return;
        }

        if (g_vga_col >= VGA_COLS) vga_cursor_newline();
        size_t idx = (size_t)(g_vga_row * VGA_COLS + g_vga_col) * 2;
        vga[idx] = (uint8_t)ch;
        vga[idx + 1] = VGA_ATTR;
        g_vga_col++;
        if (g_vga_col >= VGA_COLS) vga_cursor_newline();
        else vga_cursor_sync_hw();
}

static void vga_puts(const char *s) {
        while (*s) vga_putc(*s++);
}

static void boot_line(const char *s) {
        if (legacy_vga_enabled) vga_puts(s);
}

static int is_elf64_image(const uint8_t *p, size_t n) {
        if (!p || n < 6) return 0;
        if (p[0] != 0x7F || p[1] != 'E' || p[2] != 'L' || p[3] != 'F') return 0;
        return (p[4] == 2 && p[5] == 1);
}

__attribute__((noreturn)) static void panic_msg(const char *msg) {
        boot_line(msg);
        for (;;) {
                __asm__ volatile("cli; hlt");
        }
}

static uint32_t rd32(const uint8_t *p) {
        return (uint32_t)p[0] |
                   ((uint32_t)p[1] << 8) |
                   ((uint32_t)p[2] << 16) |
                   ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
        uint64_t lo = rd32(p);
        uint64_t hi = rd32(p + 4);
        return lo | (hi << 32);
}

static int lz4_raw_decompress_block(const uint8_t *src, size_t src_len,
                                    uint8_t *dst, size_t dst_cap,
                                    size_t *out_written) {
        const uint8_t *ip = src;
        const uint8_t *iend = src + src_len;
        uint8_t *op = dst;
        uint8_t *oend = dst + dst_cap;

        while (ip < iend) {
                uint8_t token = *ip++;
                size_t lit_len = (size_t)(token >> 4);
                if (lit_len == 15) {
                        for (;;) {
                                if (ip >= iend) return -1;
                                uint8_t s = *ip++;
                                lit_len += (size_t)s;
                                if (s != 255) break;
                        }
                }

                if ((size_t)(iend - ip) < lit_len) return -1;
                if ((size_t)(oend - op) < lit_len) return -1;
                memcpy_local(op, ip, lit_len);
                ip += lit_len;
                op += lit_len;

                if (ip >= iend) break;

                if ((size_t)(iend - ip) < 2) return -1;
                uint32_t offset = (uint32_t)ip[0] | ((uint32_t)ip[1] << 8);
                ip += 2;
                if (offset == 0 || offset > (uint32_t)(op - dst)) return -1;

                size_t match_len = (size_t)(token & 0x0F);
                if (match_len == 15) {
                        for (;;) {
                                if (ip >= iend) return -1;
                                uint8_t s = *ip++;
                                match_len += (size_t)s;
                                if (s != 255) break;
                        }
                }
                match_len += 4;
                if ((size_t)(oend - op) < match_len) return -1;

                uint8_t *m = op - offset;
                for (size_t i = 0; i < match_len; i++) op[i] = m[i];
                op += match_len;
        }

        *out_written = (size_t)(op - dst);
        return 0;
}

static int lz4f_decompress(const uint8_t *src, size_t src_len,
                           uint8_t *dst, size_t dst_cap,
                           size_t *out_size) {
        const uint8_t *p = src;
        const uint8_t *end = src + src_len;
        uint64_t content_size = 0;

        if ((size_t)(end - p) < 7) return -1;
        if (rd32(p) != LZ4F_MAGIC) return -1;
        p += 4;

        uint8_t flg = *p++;
        uint8_t bd = *p++;
        (void)bd;

        if (((flg >> 6) & 0x3) != 0x1) return -1;

        if (flg & 0x08) {
                if ((size_t)(end - p) < 8) return -1;
                content_size = rd64(p);
                p += 8;
        }
        if (flg & 0x01) {
                if ((size_t)(end - p) < 4) return -1;
                p += 4;
        }
        if ((size_t)(end - p) < 1) return -1;
        p += 1;                                                           // header checksum

        size_t out_off = 0;
        for (;;) {
                if ((size_t)(end - p) < 4) return -1;
                uint32_t blk = rd32(p);
                p += 4;
                if (blk == 0) break;

                uint32_t is_raw = blk & 0x80000000u;
                uint32_t blk_size = blk & 0x7FFFFFFFu;
                if (blk_size == 0 || (size_t)(end - p) < blk_size) return -1;

                if (is_raw) {
                        if (out_off + blk_size > dst_cap) return -1;
                        memcpy_local(dst + out_off, p, blk_size);
                        out_off += blk_size;
                } else {
                        size_t wrote = 0;
                        if (lz4_raw_decompress_block(p, blk_size, dst + out_off, dst_cap - out_off, &wrote) != 0) return -1;
                        out_off += wrote;
                }
                p += blk_size;
                if (flg & 0x10u) {
                        if ((size_t)(end - p) < 4) return -1;
                        p += 4;
                }
        }

        if (flg & 0x04u) {
                if ((size_t)(end - p) >= 4)
                        p += 4;
        }

        if (content_size != 0 && out_off != (size_t)content_size) return -1;
        *out_size = out_off;
        return 0;
}

// Program header stride is e_phentsize (may be > sizeof(phdr)); only first fields are used.
static void load_elf_image(const uint8_t *img, size_t img_len, uint64_t *entry_out) {
        if (img_len < sizeof(elf64_ehdr_t))
                panic_msg("KZIP: ELF truncated (hdr)\n");

        const elf64_ehdr_t *eh = (const elf64_ehdr_t *)img;
        if (eh->e_ident[0] != 0x7F || eh->e_ident[1] != 'E' || eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F')
                panic_msg("KZIP: ELF bad magic\n");
        if (eh->e_ident[4] != 2 || eh->e_ident[5] != 1)
                panic_msg("KZIP: ELF not 64-bit LE\n");
        if (eh->e_phoff == 0 || eh->e_phnum == 0)
                panic_msg("KZIP: ELF no program hdrs\n");
        if (eh->e_phentsize < sizeof(elf64_phdr_t) || eh->e_phentsize > 512)
                panic_msg("KZIP: ELF bad phentsize\n");

        uint64_t phtab = (uint64_t)eh->e_phoff + (uint64_t)eh->e_phnum * (uint64_t)eh->e_phentsize;
        if (phtab > (uint64_t)img_len)
                panic_msg("KZIP: ELF phdr table past image\n");

        for (uint16_t i = 0; i < eh->e_phnum; i++) {
                uint64_t row = (uint64_t)eh->e_phoff + (uint64_t)i * (uint64_t)eh->e_phentsize;
                if (row + sizeof(elf64_phdr_t) > (uint64_t)img_len)
                        panic_msg("KZIP: ELF phdr row OOB\n");
                const elf64_phdr_t *ph = (const elf64_phdr_t *)(img + row);

                if (ph->p_type != PT_LOAD)
                        continue;
                if (ph->p_offset + ph->p_filesz > (uint64_t)img_len)
                        panic_msg("KZIP: ELF PT_LOAD past image\n");

                uintptr_t dst = (uintptr_t)(ph->p_vaddr ? ph->p_vaddr : ph->p_paddr);
                if (dst == 0)
                        panic_msg("KZIP: ELF PT_LOAD vaddr 0\n");

                memcpy_local((void *)dst, img + ph->p_offset, (size_t)ph->p_filesz);
                if (ph->p_memsz > ph->p_filesz) {
                        memset_local((void *)(dst + (uintptr_t)ph->p_filesz), 0,
                                                 (size_t)(ph->p_memsz - ph->p_filesz));
                }
        }

        *entry_out = eh->e_entry;
}

/*
 * decompress_kernel() — the AxonOS analog of Linux's compressed kernel stage
 * (arch/x86/boot/compressed/head_64.S + misc.c):
 *   - preserve Linux boot_params and park its initrd under top-of-RAM,
 *   - decompress the payload LZ4 image (decompress_kernel / in-place),
 *   - load the ET_EXEC segments and zero BSS (Linux __startup_64 clear_bss),
 *   - jump to the real kernel entry (start_kernel) with boot_params in RDI.
 */
void decompress_kernel(uint64_t linux_boot_params_phys) {
        const uint8_t *payload_lz4 = _binary_build_payload_lz4_start;
        size_t payload_lz4_len = (size_t)(_binary_build_payload_lz4_end - _binary_build_payload_lz4_start);

        uint8_t *decomp = (uint8_t *)(uintptr_t)KZIP_DECOMP_PHYS;
        const size_t decomp_cap = (size_t)KZIP_DECOMP_CAP;
        size_t decomp_len = 0;
        uint64_t entry = 0;
        uint64_t preserved_boot_params = preserve_linux_bootparams(linux_boot_params_phys);

        if (legacy_vga_enabled) vga_cursor_init();

        if (payload_lz4_len == 0) panic_msg("KZIP: empty payload");
        if (rd32(payload_lz4) == LZ4F_MAGIC) {
                boot_line("Decompressing kernel...");
                if (lz4f_decompress(payload_lz4, payload_lz4_len, decomp, decomp_cap, &decomp_len) != 0) {
                        boot_line("fail!\n");
                        panic_msg("KZIP: lz4 decode fail");
                }
                boot_line("ok\n");
        } else if (is_elf64_image(payload_lz4, payload_lz4_len)) {
                boot_line("Loading kernel without compression...");

                decomp = (uint8_t *)(uintptr_t)payload_lz4;
                decomp_len = payload_lz4_len;
                boot_line("ok\n");
        } else {
                panic_msg("KZIP: unknown payload format!");
        }

        boot_line("Parsing ELF...");
        load_elf_image(decomp, decomp_len, &entry);
        boot_line("ok\n");
        if (entry == 0) panic_msg("KZIP: bad entry!");

        boot_line("Jumping to kernel entry... ok\n");
        ((void (*)(uint64_t, uint64_t))(uintptr_t)entry)(
                preserved_boot_params, (uint64_t)(uintptr_t)_end);
        panic_msg("KZIP: payload returned.");
}
