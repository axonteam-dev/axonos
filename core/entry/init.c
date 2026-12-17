/*
 * core/entry/kernel.c
 * Kernel entry point implementation
 * Author: fcexx
*/

#include <axonos.h>
#include <keyboard.h>
#include <mouse.h>
#include <input_evdev.h>
#include <stdint.h>
#include <stdio.h>
#include <gdt.h>
#include <string.h>
#include <vga.h>
#include <idt.h>
#include <pic.h>
#include <pit.h>
#include <rtc.h>
#include <heap.h>
#include <user_vma.h>
#include <pmm.h>
#include <bootmem.h>
#include <direct_map.h>
#include <ram_page_pool.h>
#include <paging.h>
#include <sysinfo.h>
#include <thread.h>
#include <smp.h>
#include <apic.h>
#include <apic_timer.h>
#include <stat.h>
#include <syscall.h>
#include <iothread.h>
#include <fs.h>
#include <ext2.h>
#include <ramfs.h>
#include <tmpfs.h>
#include <sysfs.h>
#include <fbdev.h>
#include <procfs.h>
#include <initfs.h>
#include <squashfs.h>
#include <overlayfs.h>
#include <boot_brk.h>
#include <bootparam.h>
#include <mb2_linux_shim.h>
#include <ramfs.h>
#include <fat32.h>
#include <minix.h>
#include <isofs.h>
#include <intel_chipset.h>
#include <disk.h>
#include <mmio.h>
#include <pci.h>
#include <devfs.h>
#include <user.h>
#include <serial.h>
#include <usb.h>
#include <exec.h>
#include <kmod.h>
#include <autofs_vfs.h>
#include <mount_deferred.h>
#include <klog.h>
#include <boot_logo.h>
#include <debug.h>
#include <font.h>
#include <vbe.h>
#include <cirrus.h>
#include <vmwgfx.h>
#include <vboxsvga.h>
#include <intel.h>
#include <cirrusfb.h>
#include <acpi_powerbtn.h>
#include <nvme.h>
#include <e1000.h>
#include <keyring.h>
#include <timekeeping.h>
#include <cgroup.h>
void ata_dma_init(void);
void scsi_init(void);
int pvscsi_init(void);
int mptspi_init(void);

static char g_cwd[256] = "/";
static int boot_wants_systemd;
/* Persistent install: axon.root=/dev/sdXN from the bootloader command line.
 * Empty means boot the live initfs as before. */
static char axon_root_dev[64];
static int axon_root_requested;

extern uint8_t _end[]; /* kernel end symbol from linker */
extern const char nss_dns_so_blob_start[];
extern const char nss_dns_so_blob_end[];

/*
 * Debian glibc ≥2.36 ships hollow libnss_{files,dns}.so.2 (NEEDED libc.so.6,
 * no _nss_* exports). Static busybox __libc_dlopen of ANY such DSO then loads
 * shared libc.so.6 into a static process → fatal
 * ": error while loading shared libraries:".
 *
 * Both shims are nostdlib. Install them under multiarch (glibc searches
 * /lib/x86_64-linux-gnu first) and /lib. nsswitch hosts: files dns is then
 * safe for busybox and Debian apt.
 */
extern const char nss_files_so_blob_start[];
extern const char nss_files_so_blob_end[];
extern const char axonos_system_ca_pem_start[];
extern const char axonos_system_ca_pem_end[];

static int ramfs_mkdir_p(const char *path)
{
        char tmp[512];
        size_t len;
        char *p;
        int rc;

        if (!path || path[0] != '/')
                return -1;
        len = strlen(path);
        if (len == 0 || len >= sizeof(tmp))
                return -1;
        memcpy(tmp, path, len + 1);
        /* Strip trailing slash so the final component is created too. */
        while (len > 1 && tmp[len - 1] == '/') {
                tmp[len - 1] = '\0';
                len--;
        }
        for (p = tmp + 1; *p; p++) {
                if (*p != '/')
                        continue;
                *p = '\0';
                if (tmp[1] != '\0') {
                        rc = ramfs_mkdir(tmp);
                        if (rc != 0 && rc != -4) /* -4 = EEXIST */
                                return -1;
                }
                *p = '/';
        }
        /* Final component (loop only creates parents on '/'). */
        if (tmp[1] != '\0') {
                rc = ramfs_mkdir(tmp);
                if (rc != 0 && rc != -4)
                        return -1;
        }
        return 0;
}

static int boot_parse_decimal(const char *begin, const char *end, uint32_t *out)
{
        uint32_t value = 0;
        if (!begin || !end || begin >= end || !out)
                return -1;
        for (const char *p = begin; p < end; p++) {
                if (*p < '0' || *p > '9' || value > (UINT32_MAX - (uint32_t)(*p - '0')) / 10)
                        return -1;
                value = value * 10 + (uint32_t)(*p - '0');
        }
        *out = value;
        return 0;
}

/* Resolve the packaged service account rather than baking distro UIDs into
 * the kernel. Used for tmpfs runtime directories that PID 1 seeds before
 * systemd starts systemd-networkd as its unprivileged service user. */
static int boot_lookup_passwd_ids(const char *name, uid_t *uid, gid_t *gid)
{
        char buf[8192];
        struct fs_file *file;
        ssize_t n;
        size_t name_len;
        if (!name || !uid || !gid)
                return -1;
        file = fs_open("/etc/passwd");
        if (!file)
                return -1;
        n = fs_read(file, buf, sizeof(buf) - 1, 0);
        fs_file_free(file);
        if (n <= 0 || (size_t)n >= sizeof(buf))
                return -1;
        buf[n] = '\0';
        name_len = strlen(name);
        for (size_t off = 0; off < (size_t)n;) {
                size_t end = off;
                while (end < (size_t)n && buf[end] != '\n') end++;
                size_t c1 = off;
                while (c1 < end && buf[c1] != ':') c1++;
                if (c1 - off == name_len && memcmp(buf + off, name, name_len) == 0) {
                        size_t c2 = c1 + 1;
                        while (c2 < end && buf[c2] != ':') c2++;
                        size_t c3 = c2 + 1;
                        while (c3 < end && buf[c3] != ':') c3++;
                        size_t c4 = c3 + 1;
                        while (c4 < end && buf[c4] != ':') c4++;
                        uint32_t u, g;
                        if (c2 >= end || c3 >= end || c4 >= end ||
                            boot_parse_decimal(buf + c2 + 1, buf + c3, &u) != 0 ||
                            boot_parse_decimal(buf + c3 + 1, buf + c4, &g) != 0)
                                return -1;
                        *uid = (uid_t)u;
                        *gid = (gid_t)g;
                        return 0;
                }
                off = end + (end < (size_t)n);
        }
        return -1;
}

/* Packaged configuration belongs to userspace. Seed only an absent inode,
 * including preserving empty files and dangling administrator symlinks. */
static int boot_seed_file_if_missing(const char *path, const void *data,
                                     size_t len, mode_t mode)
{
        struct stat st;
        if (vfs_lstat(path, &st) == 0)
                return 0;
        struct fs_file *file = fs_create_file(path);
        if (!file) return -1;
        ssize_t written = fs_write(file, data, len, 0);
        fs_file_free(file);
        if (written != (ssize_t)len) return -1;
        return fs_chmod(path, mode);
}

/*
 * Install into overlay upper (ramfs). Upper wins over squashfs lower — same as
 * Linux overlay. Borrowed file points at immutable boot blob (no ftruncate
 * promote, which kept failing and left stock relative gendepends.sh).
 */
static int ramfs_write_blob(const char *path, const void *blob, size_t len)
{
        char parent[512];
        char *slash;
        size_t plen;
        int rc;

        if (!path || !blob || len == 0U || path[0] != '/')
                return -1;

        plen = strlen(path);
        if (plen >= sizeof(parent))
                return -1;
        memcpy(parent, path, plen + 1);
        slash = strrchr(parent, '/');
        if (!slash)
                return -1;
        if (slash != parent) {
                *slash = '\0';
                if (ramfs_mkdir_p(parent) != 0) {
                        kprintf("blob: mkdir -p failed %s\n", parent);
                        return -1;
                }
        }

        (void)ramfs_remove(path);
        rc = ramfs_create_borrowed_file(path, blob, len);
        if (rc != 0) {
                (void)ramfs_remove(path);
                rc = ramfs_create_borrowed_file(path, blob, len);
        }
        if (rc != 0) {
                kprintf("blob: upper create failed %s rc=%d\n", path, rc);
                return -1;
        }

        {
                struct fs_file *vf = fs_open(path);
                struct stat st;
                if (!vf) {
                        kprintf("blob: vfs re-open failed %s\n", path);
                        return -1;
                }
                /* Borrowed upper is the blob itself — do not memcpy the whole
                 * DSO back through overlay (that stalled boot after NSS). */
                if (vfs_fstat(vf, &st) != 0 || (size_t)st.st_size != len) {
                        kprintf("blob: verify size mismatch %s size=%lld want=%zu\n",
                                path, (long long)st.st_size, len);
                        fs_file_free(vf);
                        return -1;
                }
                if (strstr(path, "gendepends")) {
                        char *got = (char *)kmalloc(len + 1);
                        ssize_t n;
                        if (!got) {
                                fs_file_free(vf);
                                return -1;
                        }
                        n = fs_read(vf, got, len, 0);
                        if (n != (ssize_t)len || !strstr(got, "\n/etc/init.d")) {
                                kprintf("blob: missing /etc/init.d marker %s\n", path);
                                kfree(got);
                                fs_file_free(vf);
                                return -1;
                        }
                        kfree(got);
                }
                fs_file_free(vf);
        }
        (void)ramfs_chmod(path, S_IFREG | 0755);
        return 0;
}

static int boot_write_bytes(const char *path, const void *data, size_t len)
{
        char parent[512];
        char *slash;
        size_t plen;
        struct fs_file *f;

        if (!path || path[0] != '/')
                return -1;
        plen = strlen(path);
        if (plen >= sizeof(parent))
                return -1;
        memcpy(parent, path, plen + 1);
        slash = strrchr(parent, '/');
        if (slash && slash != parent) {
                *slash = '\0';
                if (ramfs_mkdir_p(parent) != 0)
                        return -1;
        }
        f = fs_create_file(path);
        if (!f)
                f = fs_open(path);
        if (!f)
                return -1;
        (void)vfs_ftruncate(f, 0);
        if (data && len)
                (void)fs_write(f, data, len, 0);
        fs_file_free(f);
        return 0;
}

/* Preserve the distro's CA roots while adding AxonOS's built-in CA. */
static int boot_install_system_ca_bundle(const char *pem, size_t pem_len)
{
        static const char bundle_path[] = "/etc/ssl/certs/ca-certificates.crt";
        struct fs_file *f;
        struct stat st;
        uint8_t *bundle;
        size_t base_len = 0, total_len;
        int rc = 0;

        if (!pem || pem_len == 0)
                return -1;
        f = fs_open(bundle_path);
        if (f) {
                if (vfs_fstat(f, &st) == 0 && st.st_size > 0 &&
                    (uint64_t)st.st_size <= 4u * 1024u * 1024u)
                        base_len = (size_t)st.st_size;
        }
        if (pem_len > (size_t)-1 - base_len - 2u) {
                if (f) fs_file_free(f);
                return -1;
        }
        bundle = (uint8_t *)kmalloc(base_len + pem_len + 2u);
        if (!bundle) {
                if (f) fs_file_free(f);
                return -1;
        }
        if (base_len) {
                ssize_t n = fs_read(f, bundle, base_len, 0);
                if (n != (ssize_t)base_len) {
                        fs_file_free(f);
                        kfree(bundle);
                        return -1;
                }
        }
        if (f)
                fs_file_free(f);
        if (base_len && bundle[base_len - 1] != '\n')
                bundle[base_len++] = '\n';
        memcpy(bundle + base_len, pem, pem_len);
        total_len = base_len + pem_len;

        if (boot_write_bytes(bundle_path, bundle, total_len) != 0)
                rc = -1;
        /* libtls/OpenSSL commonly use this direct CA path. Make it a regular
         * combined bundle instead of a symlink that could hide the distro CA. */
        if (boot_write_bytes("/etc/ssl/cert.pem", bundle, total_len) != 0)
                rc = -1;
        kfree(bundle);
        return rc;
}

/* Load /usr/share/fonts/console.psf (PSF1, e.g. from Debian consolefonts) into
 * the console font + unimap so UTF-8 output (tmux panes, cyrillic, …) renders
 * properly instead of byte-smeared garbage.  Missing file is fine. */
static void boot_load_console_font(void) {
        struct stat st;
        if (vfs_stat("/usr/share/fonts/console.psf", &st) != 0 || st.st_size <= 0) {
                klogprintf("font: /usr/share/fonts/console.psf absent — keeping default map\n");
                return;
        }
        if (st.st_size > 4096 * 1024)
                return;
        struct fs_file *f = fs_open("/usr/share/fonts/console.psf");
        if (!f)
                return;
        void *buf = kmalloc((size_t)st.st_size);
        if (!buf) {
                fs_file_free(f);
                return;
        }
        ssize_t n = fs_read(f, buf, (size_t)st.st_size, 0);
        fs_file_free(f);
        if (n == st.st_size)
                (void)font_load_psf(buf, (size_t)st.st_size);
        kfree(buf);
}

/*
 * Linux kernel_init: late_initcall(load_system_certificate_list) then
 * integrity_load_keys(), still before run_init_process. Export the same
 * trust anchor as /etc/ssl so OpenSSL follows the usual distro layout.
 */
static void boot_load_system_certs(void)
{
        const char *pem = axonos_system_ca_pem_start;
        size_t pem_len = (size_t)(axonos_system_ca_pem_end - axonos_system_ca_pem_start);
        static const char openssl_cnf[] =
                "# System-wide OpenSSL configuration (kernel-generated)\n"
                "HOME = /root\n"
                "RANDFILE = /dev/urandom\n"
                "\n"
                "[ req ]\n"
                "default_bits = 2048\n"
                "default_md = sha256\n"
                "string_mask = utf8only\n"
                "distinguished_name = req_distinguished_name\n"
                "\n"
                "[ req_distinguished_name ]\n";

        /* Linux: late_initcall(load_system_certificate_list) copies
         * CONFIG_SYSTEM_TRUSTED_KEYS into .builtin_trusted_keys. It does
         * not run ECDSA keygen on the boot CPU. */
        klogprintf("certs: installing built-in system CA (Linux load_system_certificate_list)\n");
        if (keyring_load_system_certs() != 0)
                klogprintf("certs: keyring init failed\n");
        if (keyring_install_system_ca(pem, pem_len) != 0)
                klogprintf("certs: warning: cannot cache CA on .builtin_trusted_keys\n");
        (void)ramfs_mkdir_p("/etc/ssl/certs");
        (void)ramfs_mkdir_p("/etc/ssl/private");
        if (boot_write_bytes("/etc/ssl/openssl.cnf", openssl_cnf,
                             sizeof(openssl_cnf) - 1) != 0)
                klogprintf("certs: warning: cannot write /etc/ssl/openssl.cnf\n");
        if (pem_len == 0) {
                klogprintf("certs: built-in CA PEM empty (host openssl missing at build)\n");
                return;
        }
        if (boot_write_bytes("/etc/ssl/certs/axonos-system-ca.pem", pem, pem_len) != 0)
                klogprintf("certs: warning: cannot write axonos-system-ca.pem\n");
        if (boot_install_system_ca_bundle(pem, pem_len) != 0)
                klogprintf("certs: warning: cannot preserve distro CA bundle\n");
        klogprintf("certs: system CA ready (%zu bytes PEM) in .builtin_trusted_keys\n",
                pem_len);
}

static void ramfs_install_libnss_dns(void)
{
        size_t dns_len = (size_t)(nss_dns_so_blob_end - nss_dns_so_blob_start);
        size_t files_len = (size_t)(nss_files_so_blob_end - nss_files_so_blob_start);
        int u_files, u_dns_ma;
        char lib_target[32];
        ssize_t lib_target_len = vfs_readlink("/lib", lib_target, sizeof(lib_target) - 1);
        int merged_lib = 0;

        if (lib_target_len >= 0) {
                lib_target[lib_target_len] = '\0';
                merged_lib = strcmp(lib_target, "usr/lib") == 0 ||
                             strcmp(lib_target, "/usr/lib") == 0;
        }

        /* Do not shadow a merged-/usr symlink with a RAMFS directory. */
        if (!merged_lib) {
                (void)ramfs_mkdir("/lib");
                (void)ramfs_mkdir("/lib/x86_64-linux-gnu");
        }

        u_files = merged_lib ? 0 : fs_unlink("/lib/x86_64-linux-gnu/libnss_files.so.2");
        u_dns_ma = merged_lib ? 0 : fs_unlink("/lib/x86_64-linux-gnu/libnss_dns.so.2");
        if (!merged_lib) {
                (void)fs_unlink("/lib/libnss_files.so.2");
                (void)fs_unlink("/lib/libnss_dns.so.2");
        }
        (void)fs_unlink("/usr/lib/x86_64-linux-gnu/libnss_files.so.2");
        (void)fs_unlink("/usr/lib/x86_64-linux-gnu/libnss_dns.so.2");

        /*
         * Multiarch is what glibc searches first. Both shims are nostdlib
         * (no NEEDED libc) so static busybox can dlopen them.
         */
        if (files_len) {
                if (!merged_lib) {
                        (void)ramfs_write_blob("/lib/x86_64-linux-gnu/libnss_files.so.2",
                                                            nss_files_so_blob_start, files_len);
                        (void)ramfs_write_blob("/lib/libnss_files.so.2",
                                                            nss_files_so_blob_start, files_len);
                }
                (void)ramfs_mkdir("/usr");
                (void)ramfs_mkdir("/usr/lib");
                (void)ramfs_mkdir("/usr/lib/x86_64-linux-gnu");
                (void)ramfs_write_blob("/usr/lib/x86_64-linux-gnu/libnss_files.so.2",
                                                           nss_files_so_blob_start, files_len);
        }
        if (dns_len) {
                if (!merged_lib) {
                        (void)ramfs_write_blob("/lib/x86_64-linux-gnu/libnss_dns.so.2",
                                                            nss_dns_so_blob_start, dns_len);
                        (void)ramfs_write_blob("/lib/libnss_dns.so.2",
                                                            nss_dns_so_blob_start, dns_len);
                }
                (void)ramfs_write_blob("/usr/lib/x86_64-linux-gnu/libnss_dns.so.2",
                                                           nss_dns_so_blob_start, dns_len);
        }
}

static inline uintptr_t align_up_uintptr(uintptr_t v, uintptr_t a) {
        return (v + (a - 1)) & ~(a - 1);
}

ssize_t sysfs_show_const(char *buf, size_t size, void *priv) {
        if (!buf || size == 0) return 0;

        const char *text = (const char*)priv;
        if (!text) text = "";
        size_t len = strlen(text);
        if (len > size) len = size;
        memcpy(buf, text, len);
        if (len < size) buf[len++] = '\n';

        return (ssize_t)len;
}

ssize_t sysfs_show_cpu_name_attr(char *buf, size_t size, void *priv) {
        (void)priv;

        if (!buf || size == 0) return 0;
        const char *name = sysinfo_cpu_name();
        size_t len = strlen(name);
        if (len > size) len = size;
        memcpy(buf, name, len);
        if (len < size) buf[len++] = '\n';

        return (ssize_t)len;
}

static size_t sysfs_write_int(char *buf, size_t size, int value) {
        if (!buf || size == 0) return 0;

        char tmp[32];
        size_t n = 0;
        unsigned int v;
        int neg = 0;
        if (value < 0) { neg = 1; v = (unsigned int)(-value); }
        else v = (unsigned int)value;
        do {
                tmp[n++] = (char)('0' + (v % 10));
                v /= 10;
        } while (v && n < sizeof(tmp));
        if (neg && n < sizeof(tmp)) tmp[n++] = '-';
        size_t written = 0;
        while (n && written < size) {
                buf[written++] = tmp[--n];
        }
        return written;
}

ssize_t sysfs_show_ram_mb_attr(char *buf, size_t size, void *priv) {
        (void)priv;
        if (!buf || size == 0) return 0;

        int mb = sysinfo_ram_mb();
        if (mb < 0) {
                return sysfs_show_const(buf, size, (void*)"unknown");
        }
        
        size_t written = sysfs_write_int(buf, size, mb);
        if (written < size) buf[written++] = '\n';

        return (ssize_t)written;
}

/* Linux /sys/devices/system/cpu/{online,possible,present} — musl/glibc sysconf(_SC_NPROCESSORS_*)
 * and some tools read these before /proc/stat; a missing or wrong file yields nproc==1 despite /proc/cpuinfo. */
static ssize_t sysfs_show_cpu_range_list(char *buf, size_t size, void *priv) {
        (void)priv;
        if (!buf || size == 0) return 0;
        int n = smp_cpu_count();
        if (n < 1)
                n = 1;
        if (n > SMP_MAX_CPUS)
                n = SMP_MAX_CPUS;
        int w = (n <= 1) ? snprintf(buf, size, "0\n") : snprintf(buf, size, "0-%d\n", n - 1);
        if (w < 0)
                return 0;
        if ((size_t)w > size)
                return (ssize_t)size;
        return (ssize_t)w;
}

typedef struct {
        char name[64];
        char parent[64];
        uint32_t sectors;
        uint32_t start_lba;
        unsigned major;
        unsigned minor;
        unsigned partition;
        unsigned logical_block_size;
        unsigned removable;
        unsigned read_only;
} sysfs_block_info_t;

static sysfs_block_info_t g_sysfs_block_info[64];

static unsigned sysfs_parse_partition_name(const char *name, char *parent, size_t cap)
{
        size_t prefix = 0, len;
        const char *digits = NULL;
        unsigned part = 0;

        if (!name || !parent || cap == 0)
                return 0;
        len = strlen(name);
        if (strncmp(name, "sd", 2) == 0) {
                prefix = 2;
                while (name[prefix] >= 'a' && name[prefix] <= 'z')
                        prefix++;
                if (prefix < 3 || prefix >= len)
                        prefix = 0;
                else
                        digits = name + prefix;
        } else if (strncmp(name, "nvme", 4) == 0 || strncmp(name, "mmcblk", 6) == 0) {
                const char *p = strrchr(name, 'p');
                if (p && p > name && p[1] >= '0' && p[1] <= '9') {
                        prefix = (size_t)(p - name);
                        digits = p + 1;
                }
        }
        if (!digits) {
                strncpy(parent, name, cap - 1);
                parent[cap - 1] = '\0';
                return 0;
        }
        for (const char *p = digits; *p; p++) {
                if (*p < '0' || *p > '9') {
                        strncpy(parent, name, cap - 1);
                        parent[cap - 1] = '\0';
                        return 0;
                }
                if (part <= (0xffffffffu - (unsigned)(*p - '0')) / 10u)
                        part = part * 10u + (unsigned)(*p - '0');
        }
        if (part == 0 || prefix == 0 || prefix >= cap) {
                strncpy(parent, name, cap - 1);
                parent[cap - 1] = '\0';
                return 0;
        }
        memcpy(parent, name, prefix);
        parent[prefix] = '\0';
        return part;
}

static ssize_t sysfs_block_show_dev(char *buf, size_t size, void *priv)
{
        sysfs_block_info_t *b = (sysfs_block_info_t *)priv;
        int n;
        if (!b || !buf || size == 0)
                return 0;
        n = snprintf(buf, size, "%u:%u\n", b->major, b->minor);
        return n < 0 ? 0 : (ssize_t)((size_t)n < size ? (size_t)n : size);
}

static ssize_t sysfs_block_show_size(char *buf, size_t size, void *priv)
{
        sysfs_block_info_t *b = (sysfs_block_info_t *)priv;
        int n;
        if (!b || !buf || size == 0)
                return 0;
        n = snprintf(buf, size, "%u\n", b->sectors);
        return n < 0 ? 0 : (ssize_t)((size_t)n < size ? (size_t)n : size);
}

static ssize_t sysfs_block_show_start(char *buf, size_t size, void *priv)
{
        sysfs_block_info_t *b = (sysfs_block_info_t *)priv;
        int n;
        if (!b || !buf || size == 0)
                return 0;
        n = snprintf(buf, size, "%u\n", b->start_lba);
        return n < 0 ? 0 : (ssize_t)((size_t)n < size ? (size_t)n : size);
}

static ssize_t sysfs_block_show_partition(char *buf, size_t size, void *priv)
{
        sysfs_block_info_t *b = (sysfs_block_info_t *)priv;
        int n;
        if (!b || !buf || size == 0)
                return 0;
        n = snprintf(buf, size, "%u\n", b->partition);
        return n < 0 ? 0 : (ssize_t)((size_t)n < size ? (size_t)n : size);
}

static ssize_t sysfs_block_show_ro(char *buf, size_t size, void *priv)
{
        sysfs_block_info_t *b = (sysfs_block_info_t *)priv;
        int n;
        if (!b || !buf || size == 0)
                return 0;
        n = snprintf(buf, size, "%u\n", b->read_only);
        return n < 0 ? 0 : (ssize_t)((size_t)n < size ? (size_t)n : size);
}

static ssize_t sysfs_block_show_removable(char *buf, size_t size, void *priv)
{
        sysfs_block_info_t *b = (sysfs_block_info_t *)priv;
        int n;
        if (!b || !buf || size == 0)
                return 0;
        n = snprintf(buf, size, "%u\n", b->removable);
        return n < 0 ? 0 : (ssize_t)((size_t)n < size ? (size_t)n : size);
}

static ssize_t sysfs_block_show_logical_block_size(char *buf, size_t size, void *priv)
{
        sysfs_block_info_t *b = (sysfs_block_info_t *)priv;
        int n;
        if (!b || !buf || size == 0)
                return 0;
        n = snprintf(buf, size, "%u\n", b->logical_block_size);
        return n < 0 ? 0 : (ssize_t)((size_t)n < size ? (size_t)n : size);
}

static void sysfs_block_create_attr(const char *path, sysfs_show_t show,
                                   sysfs_block_info_t *info)
{
        struct sysfs_attr attr = { show, NULL, info };
        (void)sysfs_create_file(path, &attr);
}

static void kernel_sysfs_populate_block_devices(void)
{
        int count = devfs_block_count();
        if (count > (int)(sizeof(g_sysfs_block_info) / sizeof(g_sysfs_block_info[0])))
                count = (int)(sizeof(g_sysfs_block_info) / sizeof(g_sysfs_block_info[0]));
        (void)sysfs_mkdir("/sys/block");
        (void)sysfs_mkdir("/sys/class");
        (void)sysfs_mkdir("/sys/class/block");
        (void)sysfs_mkdir("/sys/dev");
        (void)sysfs_mkdir("/sys/dev/block");

        for (int i = 0; i < count; i++) {
                sysfs_block_info_t *b = &g_sysfs_block_info[i];
                char name[64], devpath[80], parentpath[128], blockpath[160];
                char path[224], target[160], devnum[32];
                int device_id = -1;
                uint32_t sectors = 0, start_lba = 0;
                struct stat st;

                memset(b, 0, sizeof(*b));
                if (devfs_block_get(i, name, sizeof(name), &device_id, &sectors) != 0 ||
                    name[0] == '\0' || strcmp(name, "cdrom") == 0)
                        continue;
                strncpy(b->name, name, sizeof(b->name) - 1);
                b->name[sizeof(b->name) - 1] = '\0';
                b->sectors = sectors;
                snprintf(devpath, sizeof(devpath), "/dev/%s", name);
                if (devfs_get_block_geom(devpath, NULL, &start_lba, NULL) == 0)
                        b->start_lba = start_lba;
                b->partition = sysfs_parse_partition_name(name, b->parent,
                                                          sizeof(b->parent));
                b->logical_block_size = (unsigned)devfs_get_logical_block_size(devpath);
                b->removable = (strncmp(name, "sr", 2) == 0) ? 1u : 0u;
                b->read_only = b->removable;
                if (vfs_lstat(devpath, &st) == 0) {
                        uint32_t rdev = (uint32_t)st.st_rdev;
                        b->major = (rdev >> 8) & 0xfffu;
                        b->minor = rdev & 0xffu;
                } else {
                        /* Match the simplified major/minor scheme in devfs. */
                        if (name[0] == 's' && name[1] == 'd' &&
                            name[2] >= 'a' && name[2] <= 'z') {
                                b->major = 8;
                                b->minor = (unsigned)(name[2] - 'a') * 16u + b->partition;
                        } else if (name[0] == 's' && name[1] == 'r') {
                                b->major = 11;
                                for (const char *p = name + 2; *p >= '0' && *p <= '9'; p++)
                                        b->minor = b->minor * 10u + (unsigned)(*p - '0');
                        } else if (strncmp(name, "nvme", 4) == 0) {
                                b->major = 259;
                                b->minor = (unsigned)device_id;
                        }
                }

                if (b->partition) {
                        snprintf(parentpath, sizeof(parentpath), "/sys/block/%s", b->parent);
                        (void)sysfs_mkdir(parentpath);
                        snprintf(blockpath, sizeof(blockpath), "%s/%s", parentpath, name);
                } else {
                        snprintf(blockpath, sizeof(blockpath), "/sys/block/%s", name);
                }
                (void)sysfs_mkdir(blockpath);
                snprintf(path, sizeof(path), "%s/dev", blockpath);
                sysfs_block_create_attr(path, sysfs_block_show_dev, b);
                snprintf(path, sizeof(path), "%s/size", blockpath);
                sysfs_block_create_attr(path, sysfs_block_show_size, b);
                snprintf(path, sizeof(path), "%s/ro", blockpath);
                sysfs_block_create_attr(path, sysfs_block_show_ro, b);
                snprintf(path, sizeof(path), "%s/removable", blockpath);
                sysfs_block_create_attr(path, sysfs_block_show_removable, b);
                snprintf(path, sizeof(path), "%s/queue", blockpath);
                (void)sysfs_mkdir(path);
                snprintf(path, sizeof(path), "%s/queue/logical_block_size", blockpath);
                sysfs_block_create_attr(path, sysfs_block_show_logical_block_size, b);
                if (b->partition) {
                        snprintf(path, sizeof(path), "%s/partition", blockpath);
                        sysfs_block_create_attr(path, sysfs_block_show_partition, b);
                        snprintf(path, sizeof(path), "%s/start", blockpath);
                        sysfs_block_create_attr(path, sysfs_block_show_start, b);
                }

                if (b->partition)
                        snprintf(target, sizeof(target), "../../block/%s/%s", b->parent, name);
                else
                        snprintf(target, sizeof(target), "../../block/%s", name);
                snprintf(path, sizeof(path), "/sys/class/block/%s", name);
                (void)sysfs_create_symlink(path, target);
                snprintf(devnum, sizeof(devnum), "%u:%u", b->major, b->minor);
                snprintf(path, sizeof(path), "/sys/dev/block/%s", devnum);
                (void)sysfs_create_symlink(path, target);
        }
}

/* Populate default sysfs tree when userspace mounts sysfs via SYS_mount. */
void kernel_sysfs_populate_default(void) {
        sysfs_mkdir("/sys/kernel");
        sysfs_mkdir("/sys/class");
        sysfs_mkdir("/sys/bus");
        sysfs_mkdir("/sys/fs");
        sysfs_mkdir("/sys/fs/cgroup");
        sysfs_mkdir("/sys/bus/scsi");
        sysfs_mkdir("/sys/bus/scsi/devices");
        sysfs_mkdir("/sys/bus/ata");
        sysfs_mkdir("/sys/bus/ata/devices");
        sysfs_mkdir("/sys/bus/ide");
        sysfs_mkdir("/sys/bus/ide/devices");
        sysfs_mkdir("/sys/bus/platform");
        sysfs_mkdir("/sys/bus/platform/devices");
        sysfs_mkdir("/sys/devices/system/cpu");
        static const struct sysfs_attr attr_cpu = { sysfs_show_cpu_name_attr, NULL, NULL };
        static const struct sysfs_attr attr_ram = { sysfs_show_ram_mb_attr, NULL, NULL };
        static const struct sysfs_attr attr_cpu_range = { sysfs_show_cpu_range_list, NULL, NULL };
        sysfs_create_file("/sys/kernel/cpu_name", &attr_cpu);
        sysfs_create_file("/sys/kernel/ram_mb", &attr_ram);
        sysfs_create_file("/sys/devices/system/cpu/online", &attr_cpu_range);
        sysfs_create_file("/sys/devices/system/cpu/possible", &attr_cpu_range);
        sysfs_create_file("/sys/devices/system/cpu/present", &attr_cpu_range);
        {
                int nc = smp_cpu_count();
                if (nc < 1)
                        nc = 1;
                if (nc > SMP_MAX_CPUS)
                        nc = SMP_MAX_CPUS;
                for (int i = 0; i < nc; i++) {
                        char path[80];
                        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d", i);
                        sysfs_mkdir(path);
                }
        }
        kernel_sysfs_populate_block_devices();
        usb_sysfs_populate_default();
        pci_sysfs_init();  /* /sys/bus/pci/devices для lspci */
        /* Video registers /dev/fb0 before /sys exists — publish graphics sysfs now. */
        fbdev_sysfs_publish_late();
        keyboard_publish_sysfs();
        mouse_publish_sysfs();
        syscall_net_sysfs_publish();
#if defined(AUTOFS_CONTROL_DEVICE) && AUTOFS_CONTROL_DEVICE
        axon_autofs_publish_sysfs();
#endif
}

static int boot_try_run_init(void) {
        /* Alpine boots /sbin/init (BusyBox PID 1), whose inittab runs OpenRC
         * sysinit, boot and default before starting getty. /linuxrc is a
         * fallback for older initfs images, not the primary init path. */
        static const char *candidates[] = {
                "/sbin/init",
                "/linuxrc",
                "/sbin/openrc-init",
                "/usr/sbin/openrc-init",
                "/bin/sh",
                NULL
        };
        static const char *systemd_candidates[] = {
                "/usr/lib/systemd/systemd",
                /* Do not retry Debian's /sbin/init symlink to systemd, or
                 * run the BusyBox /linuxrc entry after PID 1 exits.
                 * Go straight to a usable emergency shell instead. */
                "/bin/sh",
                NULL
        };
        const char *const *init_paths = boot_wants_systemd ? systemd_candidates : candidates;
        for (int i = 0; init_paths[i]; i++) {
                const char *p = init_paths[i];
                struct stat st;
                if (vfs_stat(p, &st) != 0) {
                        klogprintf("boot: skip init %s (not found)\n", p);
                        continue;
                }
                /* Accept regular files and symlinks (symlinks already resolved by exec). */
                if (!((st.st_mode & S_IFREG) == S_IFREG || (st.st_mode & S_IFLNK) == S_IFLNK)) continue;
                const char *argv0[3] = { p, NULL, NULL };
                if (strcmp(p, "/bin/sh") == 0) {
                        argv0[1] = "-i";
                }
                static const char *init_env[] = {
                        "HOME=/root",
                        "PATH=/bin:/sbin:/usr/bin:/usr/sbin",
                        "SHELL=/bin/sh",
                        "TERM=linux",
                        "LC_ALL=C.UTF-8",
                        "LANG=C.UTF-8",
                        "LOCPATH=/usr/lib/locale",
                        "TERMINFO_DIRS=/usr/share/terminfo",
                        "USER=root",
                        "PS1=[\\u@\\h \\W]\\$ ",
                        NULL
                };
                static const char *systemd_env[] = {
                        "HOME=/root",
                        "PATH=/bin:/sbin:/usr/bin:/usr/sbin",
                        "SHELL=/bin/sh",
                        "TERM=linux",
                        "LC_ALL=C.UTF-8",
                        "LANG=C.UTF-8",
                        "LOCPATH=/usr/lib/locale",
                        "TERMINFO_DIRS=/usr/share/terminfo",
                        "USER=root",
                        "SYSTEMD_LOG_TARGET=null",
                        "SYSTEMD_LOG_LEVEL=emerg",
                        "SYSTEMD_LOG_COLOR=1",
                        "SYSTEMD_COLORS=1",
                        NULL
                };
                const char *const *init_environment = boot_wants_systemd ? systemd_env : init_env;
                if (strcmp(p, "/bin/sh") == 0) {
                        thread_t *t = thread_current();
                        if (t) {
                                int tty = devfs_get_active();
                                if (!t->fds[0] || !devfs_is_tty_file(t->fds[0])) {
                                        struct fs_file *console = devfs_open_direct("/dev/console");
                                        if (console) {
                                                if (fs_file_account(console) == 0) {
                                                        if (t->fds[0]) {
                                                                struct fs_file *old = t->fds[0];
                                                                t->fds[0] = NULL;
                                                                fs_file_fd_close(old);
                                                                fs_file_free(old);
                                                        }
                                                        t->fds[0] = console;
                                                        fs_file_fd_open(console);
                                                } else {
                                                        fs_file_free(console);
                                                }
                                        }
                                }
                                if (!t->fds[1] && t->fds[0]) { t->fds[1] = t->fds[0]; t->fds[1]->refcount++; fs_file_fd_open(t->fds[1]); }
                                if (!t->fds[2] && t->fds[0]) { t->fds[2] = t->fds[0]; t->fds[2]->refcount++; fs_file_fd_open(t->fds[2]); }
                                t->attached_tty = tty;
                                t->sid = (int)(t->tid ? t->tid : 1);
                                t->pgid = (int)(t->tid ? t->tid : 1);
                                devfs_set_tty_fg_pgrp(tty, t->pgid);
                                if (t->fds[0] && devfs_is_tty_file(t->fds[0])) {
                                        (void)devfs_set_tty_controlling_sid(t->fds[0], t->sid);
                                        (void)devfs_tty_attach_thread(t->fds[0], t);
                                }
                                klogprintf("boot: fallback shell tty=%d sid=%d pgid=%d\n",
                                        tty, t->sid, t->pgid);
                        }
                }
                klogprintf("boot: trying init %s\n", p);
                {
                        thread_t *bt = thread_current();
                        if (bt)
                                exec_boot_ensure_stdio(bt);
                }
                int rc = kernel_execve_init_from_path(p, argv0, init_environment);
                if (rc == -3) {
                        /* Transient exec layout race: one bounded retry for early boot init path. */
                        rc = kernel_execve_init_from_path(p, argv0, init_environment);
                }
                if (rc == 0) {
                        int init_tid = thread_get_init_user_tid();
                        thread_t *exited = init_tid >= 0 ? thread_get(init_tid) : NULL;
                        if (exited && exited->state == THREAD_TERMINATED)
                                klogprintf("boot: init %s exited status=0x%x tid=%d; trying fallback\n",
                                        p, (unsigned)exited->exit_status, init_tid);
                        else
                                klogprintf("boot: init %s exited; trying fallback\n", p);
                        if (strcmp(p, "/bin/sh") == 0) {
                                i--;
                                klogprintf("boot: emergency shell exited; respawning /bin/sh -i\n");
                                thread_sleep(500);
                        }
                        continue;
                }
                klogprintf("boot: init %s returned rc=%d\n", p, rc);

        }
        return -1;
}

/* Accept root=/dev/... and the older axon.root=/dev/... spelling. The last
 * root option wins, as with repeated Linux command-line parameters. */
static void boot_parse_root_option(const char *cmdline, size_t len)
{
        if (!cmdline)
                return;
        for (size_t i = 0; i < len; i++) {
                if (i && cmdline[i - 1] != ' ' && cmdline[i - 1] != '\t' &&
                    cmdline[i - 1] != '\n' && cmdline[i - 1] != '\r')
                        continue;
                size_t kl = 0;
                if (len - i >= 5 && memcmp(cmdline + i, "root=", 5) == 0)
                        kl = 5;
                else if (len - i >= 10 && memcmp(cmdline + i, "axon.root=", 10) == 0)
                        kl = 10;
                else
                        continue;
                axon_root_requested = 1;
                size_t j = i + kl;
                while (j < len && cmdline[j] && cmdline[j] != ' ' &&
                       cmdline[j] != '\t' && cmdline[j] != '\n' &&
                       cmdline[j] != '\r')
                        j++;
                size_t n = j - (i + kl);
                if (!n || n >= sizeof(axon_root_dev)) {
                        axon_root_dev[0] = '\0';
                        continue;
                }
                memcpy(axon_root_dev, cmdline + i + kl, n);
                axon_root_dev[n] = '\0';
        }
}

static uint32_t boot_le32(const uint8_t *p)
{
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t boot_le64(const uint8_t *p)
{
        return (uint64_t)boot_le32(p) | ((uint64_t)boot_le32(p + 4) << 32);
}

static int boot_text_equal_nocase(const char *a, const char *b, size_t n)
{
        if (!a || !b)
                return 0;
        for (size_t i = 0; i < n; i++) {
                unsigned char ca = (unsigned char)a[i];
                unsigned char cb = (unsigned char)b[i];
                if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
                if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
                if (ca != cb)
                        return 0;
                if (!ca)
                        return 0;
        }
        return 1;
}

static int boot_guid_equal_text(const uint8_t *guid, const char *text)
{
        char formatted[40];
        static const char hex[] = "0123456789abcdef";
        char *p = formatted;

        if (!guid || !text)
                return 0;
        for (int i = 0; i < 16; i++) {
                int src;
                if (i == 4 || i == 6 || i == 8 || i == 10)
                        *p++ = '-';
                src = (i == 0) ? 3 : (i == 1) ? 2 : (i == 2) ? 1 : (i == 3) ? 0
                    : (i == 4) ? 5 : (i == 5) ? 4
                    : (i == 6) ? 7 : (i == 7) ? 6
                    : i;
                p[0] = hex[(guid[src] >> 4) & 15];
                p[1] = hex[guid[src] & 15];
                p += 2;
        }
        *p = '\0';
        if (strlen(text) == 36)
                return boot_text_equal_nocase(formatted, text, 36);
        return 0;
}

static int boot_read_ext2_uuid(int device_id, uint32_t start_lba,
                                char out[37])
{
        uint8_t sb[1024];
        static const char hex[] = "0123456789abcdef";

        if (disk_read_sectors(device_id, start_lba + 2, sb, 2) != 0)
                return -1;
        if (sb[0x38] != 0x53 || sb[0x39] != 0xef)
                return -1;
        char *p = out;
        const uint8_t *uuid = sb + 104;
        for (int i = 0; i < 16; i++) {
                if (i == 4 || i == 6 || i == 8 || i == 10)
                        *p++ = '-';
                *p++ = hex[uuid[i] >> 4];
                *p++ = hex[uuid[i] & 15];
        }
        *p = '\0';
        return 0;
}

static int boot_read_fat_uuid(int device_id, uint32_t start_lba,
                              char out[13])
{
        uint8_t boot[512];
        uint16_t serial;

        if (disk_read_sectors(device_id, start_lba, boot, 1) != 0)
                return -1;
        if (boot[510] != 0x55 || boot[511] != 0xaa)
                return -1;
        serial = (uint16_t)(boot[39] | ((uint16_t)boot[40] << 8));
        (void)serial;
        snprintf(out, 13, "%02X%02X-%02X%02X",
                 boot[42], boot[43], boot[40], boot[39]);
        if (boot[39] == 0 && boot[40] == 0 && boot[41] == 0 && boot[42] == 0)
                return -1;
        return 0;
}

static int boot_gpt_part_match(int device_id, uint32_t start_lba,
                               uint32_t sectors, const char *kind,
                               const char *value)
{
        uint8_t hdr[512], *ents = NULL;
        uint64_t part_lba;
        uint32_t part_count, ent_sz, nsec, bytes, i;

        if (disk_read_sectors(device_id, 1, hdr, 1) != 0)
                return 0;
        if (memcmp(hdr, "EFI PART", 8) != 0)
                return 0;
        part_lba = boot_le64(hdr + 72);
        part_count = boot_le32(hdr + 80);
        ent_sz = boot_le32(hdr + 84);
        if (part_lba < 2 || part_count == 0 || part_count > 128 || ent_sz < 128 || ent_sz > 512)
                return 0;
        bytes = part_count * ent_sz;
        nsec = (bytes + 511u) / 512u;
        if (nsec == 0 || nsec > 32)
                return 0;
        ents = kmalloc(nsec * 512u);
        if (!ents)
                return 0;
        if (disk_read_sectors(device_id, (uint32_t)part_lba, ents, nsec) != 0) {
                kfree(ents);
                return 0;
        }
        for (i = 0; i < part_count; i++) {
                const uint8_t *e = ents + i * ent_sz;
                uint64_t first = boot_le64(e + 32);
                uint64_t last = boot_le64(e + 40);

                if (first != start_lba || first > last)
                        continue;
                if (strcmp(kind, "PARTUUID") == 0 && boot_guid_equal_text(e + 16, value)) {
                        kfree(ents);
                        return 1;
                }
                if (strcmp(kind, "PARTLABEL") == 0) {
                        char label[37];
                        size_t j, k;
                        for (j = 0, k = 0; j < 36 && k < 72; j++, k += 2) {
                                uint16_t c = (uint16_t)e[56 + k] |
                                             ((uint16_t)e[57 + k] << 8);
                                if (!c)
                                        break;
                                if (c > 0xff)
                                        c = '?';
                                label[j] = (char)c;
                        }
                        label[j] = '\0';
                        if (strcmp(label, value) == 0) {
                                kfree(ents);
                                return 1;
                        }
                }
        }
        kfree(ents);
        (void)sectors;
        return 0;
}

static int boot_resolve_root_identifier(const char *value)
{
        char name[40];
        int count = devfs_block_count();

        if (!value)
                return -1;
        if (strncmp(value, "/dev/", 5) == 0)
                return devfs_get_block_geom(value, NULL, NULL, NULL) == 0 ? 0 : -1;

        for (int i = 0; i < count; i++) {
                int device_id = -1;
                uint32_t start_lba = 0, sectors = 0;

                if (devfs_block_get(i, name, sizeof(name), &device_id, &sectors) != 0)
                        continue;
                char path[64];
                if (name[0] == '/')
                        snprintf(path, sizeof(path), "%s", name);
                else
                        snprintf(path, sizeof(path), "/dev/%s", name);
                if (devfs_get_block_geom(path, &device_id, &start_lba, &sectors) != 0)
                        continue;

                if (strncmp(value, "PARTUUID=", 9) == 0) {
                        if (boot_gpt_part_match(device_id, start_lba, sectors,
                                                "PARTUUID", value + 9)) {
                                strncpy(axon_root_dev, path, sizeof(axon_root_dev) - 1);
                                axon_root_dev[sizeof(axon_root_dev) - 1] = '\0';
                                return 0;
                        }
                } else if (strncmp(value, "PARTLABEL=", 10) == 0) {
                        if (boot_gpt_part_match(device_id, start_lba, sectors,
                                                "PARTLABEL", value + 10)) {
                                strncpy(axon_root_dev, path, sizeof(axon_root_dev) - 1);
                                axon_root_dev[sizeof(axon_root_dev) - 1] = '\0';
                                return 0;
                        }
                } else if (strncmp(value, "UUID=", 5) == 0) {
                        char uuid[37];
                        if (boot_read_ext2_uuid(device_id, start_lba, uuid) == 0 &&
                            boot_text_equal_nocase(uuid, value + 5, 36) && strlen(value + 5) == 36) {
                                strncpy(axon_root_dev, path, sizeof(axon_root_dev) - 1);
                                axon_root_dev[sizeof(axon_root_dev) - 1] = '\0';
                                return 0;
                        }
                        char fat_uuid[13];
                        if (boot_read_fat_uuid(device_id, start_lba, fat_uuid) == 0 &&
                            boot_text_equal_nocase(fat_uuid, value + 5, 12) && strlen(value + 5) == 12) {
                                strncpy(axon_root_dev, path, sizeof(axon_root_dev) - 1);
                                axon_root_dev[sizeof(axon_root_dev) - 1] = '\0';
                                return 0;
                        }
                } else if (strncmp(value, "LABEL=", 6) == 0) {
                        char sb[1024];
                        if (disk_read_sectors(device_id, start_lba + 2, (uint8_t *)sb, 2) == 0 &&
                            sb[0x38] == 0x53 && sb[0x39] == 0xef) {
                                char label[17];
                                memcpy(label, sb + 120, 16);
                                label[16] = '\0';
                                for (int j = 0; j < 16; j++) if (label[j] == ' ') label[j] = '\0';
                                if (strcmp(label, value + 6) == 0) {
                                        strncpy(axon_root_dev, path, sizeof(axon_root_dev) - 1);
                                        axon_root_dev[sizeof(axon_root_dev) - 1] = '\0';
                                        return 0;
                                }
                        }
                        uint8_t fat[512];
                        if (disk_read_sectors(device_id, start_lba, fat, 1) == 0) {
                                char label[12];
                                memcpy(label, fat + 71, 11);
                                label[11] = '\0';
                                for (int j = 10; j >= 0 && label[j] == ' '; j--) label[j] = '\0';
                                if (strcmp(label, value + 6) == 0) {
                                        strncpy(axon_root_dev, path, sizeof(axon_root_dev) - 1);
                                        axon_root_dev[sizeof(axon_root_dev) - 1] = '\0';
                                        return 0;
                                }
                        }
                }
        }
        return -1;
}

static void boot_select_init(uint32_t magic, uint64_t info)
{
        if (magic != 0x36d76289u || !info)
                return;
        const uint8_t *p = (const uint8_t *)(uintptr_t)info;
        uint32_t total = *(const uint32_t *)p;
        if (total < 16 || total > 1024u * 1024u)
                return;
        for (uint32_t off = 8; off + 8 <= total; ) {
                uint32_t type = *(const uint32_t *)(p + off);
                uint32_t size = *(const uint32_t *)(p + off + 4);
                if (size < 8 || size > total - off)
                        break;
                if (type == 1 && size > 8) {
                        const char *cmdline = (const char *)(p + off + 8);
                        size_t len = size - 8;
                        size_t n = 0;
                        while (n < len && cmdline[n]) n++;
                        /* Keep the real boot command line for /proc/cmdline (systemd reads it). */
                        procfs_set_kernel_cmdline(cmdline, n);
                        if (n < len)
                                syscall_configure_init_trace(cmdline);
                        if (n < len && strstr(cmdline, "axon.init=systemd"))
                                boot_wants_systemd = 1;
                        boot_parse_root_option(cmdline, n);
                        if (axon_root_requested && axon_root_dev[0] &&
                            boot_resolve_root_identifier(axon_root_dev) != 0)
                                axon_root_dev[0] = '\0';
                }
                if (size > UINT32_MAX - 7u)
                        break;
                off += (size + 7u) & ~7u;
        }
}

/* Replace the live ramfs/overlay root with a persistent block filesystem.
 * Probe enabled filesystem drivers and never fall back after an explicit root. */
static int boot_mount_disk_root(void)
{
        int dev_id = -1;
        uint32_t start_lba = 0, sectors = 0;
        struct fs_driver *old_root, *disk_drv = NULL;
        const char *fs_name = "unknown";
        int unmounted = 0;

        if (!axon_root_dev[0])
                return -1;
        if (devfs_get_block_geom(axon_root_dev, &dev_id, &start_lba, &sectors) != 0) {
                klogprintf("boot: disk root %s: block device not found\n", axon_root_dev);
                return -1;
        }
#ifdef EXT2_SUPPORT
        if (ext2_probe_and_mount_geom(dev_id, start_lba, sectors) == 0) {
                disk_drv = ext2_get_driver();
                fs_name = "ext2";
        }
#endif
#ifdef FAT32_SUPPORT
        if (!disk_drv && fat32_probe_and_mount_geom(dev_id, start_lba) == 0) {
                disk_drv = fat32_get_driver();
                fs_name = "fat32";
        }
#endif
#ifdef MINIX_SUPPORT
        if (!disk_drv && minix_probe_and_mount_geom(dev_id, start_lba) == 0) {
                disk_drv = minix_get_driver();
                fs_name = "minix";
        }
#endif
#ifdef ISO9660_SUPPORT
        if (!disk_drv && isofs_probe_and_mount(dev_id, start_lba, sectors) == 0) {
                disk_drv = isofs_get_driver();
                fs_name = "iso9660";
        }
#endif
        if (!disk_drv) {
                klogprintf("boot: disk root %s: supported filesystem probe failed\n", axon_root_dev);
                return -1;
        }

        old_root = fs_get_mount_driver_exact("/");
        if (fs_unmount("/") == 0)
                unmounted = 1;
        if (!unmounted || fs_mount("/", disk_drv) != 0) {
                klogprintf("boot: disk root %s: failed to mount as /\n", axon_root_dev);
#ifdef EXT2_SUPPORT
                if (strcmp(fs_name, "ext2") == 0) ext2_unmount_cleanup();
#endif
#ifdef FAT32_SUPPORT
                if (strcmp(fs_name, "fat32") == 0) fat32_unmount_cleanup();
#endif
#ifdef MINIX_SUPPORT
                if (strcmp(fs_name, "minix") == 0) minix_unmount_cleanup();
#endif
#ifdef ISO9660_SUPPORT
                if (strcmp(fs_name, "iso9660") == 0) isofs_unmount_cleanup();
#endif
                if (unmounted && old_root) {
                        (void)fs_mount("/", old_root);
                        (void)fs_mount_set_source("/", "initfs");
                }
                return -1;
        }
        fs_mount_set_source("/", axon_root_dev);
        klogprintf("boot: disk root %s mounted as / (%s)\n", axon_root_dev, fs_name);
        return 0;
}

/* An explicitly requested persistent root must never silently become a
 * volatile live root. Otherwise users can write data to the wrong filesystem
 * after a missing disk, failed probe or failed mount. */
static int boot_mount_requested_root(void)
{
        if (!axon_root_requested)
                return 0;
        if (!axon_root_dev[0])
                return -1;
#ifdef EXT2_SUPPORT
        return boot_mount_disk_root();
#else
        return -1;
#endif
}

/*
 * start_kernel() — the AxonOS analog of Linux init/main.c start_kernel().
 * The decompressor (boot/kzip_stub.c decompress_kernel) has already imaged
 * this ELF at its link-time address with BSS cleared and jumps here with
 * (multiboot_magic, multiboot_info, stub_end) in RDI/RSI/RDX.
 */
void start_kernel(uint32_t multiboot_magic, uint64_t multiboot_info, uint64_t stub_end) {
        boot_select_init(multiboot_magic, multiboot_info);
        enable_cursor();
        sysinfo_init(multiboot_magic, multiboot_info);

        /* Linux boot_params (zeropage): filled by real linux+initrd loaders, or synthesized
         * from Multiboot2 module2 by mb2_linux_shim (GRUB does not pass boot_params with multiboot2). */
        static __attribute__((aligned(4096))) uint8_t axon_synth_bootparams[LINUX_BOOTPARAM_MIN_SIZE];
        uint64_t axon_boot_params_phys = 0;
        if (multiboot_magic == 0x36d76289u && multiboot_info != 0) {
                if (mb2_linux_shim_fill_bootparams(multiboot_magic, multiboot_info, axon_synth_bootparams,
                                                                                   sizeof axon_synth_bootparams, "initfs") == 0)
                        axon_boot_params_phys = (uint64_t)(uintptr_t)axon_synth_bootparams;
        }

        /* Treat the firmware map as a set, not a single high-water mark.
         * The compressed stub's stack, tables and saved MB2 block remain live. */
        static struct bootmem bootmem;
        if (bootmem_from_multiboot(&bootmem, multiboot_magic,
                                   (const void *)(uintptr_t)multiboot_info,
                                   MMIO_IDENTITY_LIMIT) != 0 ||
            bootmem_reserve(&bootmem, 0, (uintptr_t)_end) != 0 ||
            stub_end < 0x08000000ULL ||
            bootmem_reserve(&bootmem, 0x08000000ULL, stub_end) != 0) {
                kprintf("fatal: invalid or unavailable boot memory map\n");
                for (;;) asm volatile("cli; hlt");
        }
        /* Report RAM beyond the identity map separately; it cannot be fed to
         * the PMM until physical addresses have a stable kernel-only mapping. */
        {
                static struct bootmem all_bootmem;
                if (bootmem_from_multiboot(&all_bootmem, multiboot_magic,
                                           (const void *)(uintptr_t)multiboot_info,
                                           1ULL << 52) == 0)
                        kprintf("bootmem: usable above 4 GiB after boot reservations: %llu MiB (unmanaged)\n",
                                (unsigned long long)(bootmem_free_bytes(&all_bootmem,
                                        MMIO_IDENTITY_LIMIT, 1ULL << 52) >> 20));
                else
                        kprintf("bootmem: unable to count RAM above identity limit\n");
        }
        if (axon_boot_params_phys) {
                uintptr_t rd_start = 0;
                size_t rd_size = 0;
                if (linux_bootparams_ramdisk((const void *)(uintptr_t)axon_boot_params_phys,
                                             &rd_start, &rd_size) == 0 && rd_size) {
                        if (rd_size > ~(uintptr_t)0 - rd_start ||
                            bootmem_reserve(&bootmem, rd_start, rd_start + rd_size) != 0) {
                                kprintf("fatal: invalid ramdisk reservation\n");
                                for (;;) asm volatile("cli; hlt");
                        }
                }
        }

        /*
         * GRUB allocates very large Multiboot modules top-down. Relocate before
         * PCI/video so the image cannot sit in a BAR/aperture or in the mid-RAM
         * window where the identity heap prefers to live (USER_STACK_TOP+32MiB =
         * 0x62000000 used to collide with that policy and show up later as
         * "cpio magic not found" with a .text-looking head).
         *
         * Park the initrd under the top of RAM; keep the heap strictly below it.
         * Never land on the Multiboot/GRUB linear framebuffer.
         */
        if (axon_boot_params_phys) {
                uintptr_t rd_start = 0;
                size_t rd_size = 0;
                if (linux_bootparams_ramdisk((const void *)(uintptr_t)axon_boot_params_phys,
                                                                         &rd_start, &rd_size) == 0) {
                        uint64_t fb_lo = 0, fb_hi = 0;
                        if (multiboot_magic == 0x36d76289u && multiboot_info != 0) {
                                uint8_t *p = (uint8_t *)(uintptr_t)multiboot_info;
                                uint32_t total_size = *(uint32_t *)p;
                                if (total_size >= 16u && total_size <= (64u * 1024u * 1024u)) {
                                        uint32_t off = 8;
                                        while (off + 8u <= total_size) {
                                                uint32_t tag_type = *(uint32_t *)(p + off);
                                                uint32_t tag_size = *(uint32_t *)(p + off + 4);
                                                if (tag_size < 8u) break;
                                                if ((uint64_t)off + (uint64_t)tag_size > (uint64_t)total_size) break;
                                                if (tag_type == 0u) break;
                                                if (tag_type == 8u && tag_size >= 32u) {
                                                        uint64_t fb_addr = *(uint64_t *)(p + off + 8);
                                                        uint32_t pitch = *(uint32_t *)(p + off + 16);
                                                        uint32_t height = *(uint32_t *)(p + off + 24);
                                                        if (fb_addr && fb_addr != 0xB8000ULL && fb_addr != 0xB0000ULL &&
                                                                pitch && height) {
                                                                uint64_t fb_sz = (uint64_t)pitch * (uint64_t)height;
                                                                if (fb_sz > 0 && fb_addr + fb_sz > fb_addr) {
                                                                        fb_lo = fb_addr;
                                                                        fb_hi = fb_addr + fb_sz;
                                                                }
                                                        }
                                                        break;
                                                }
                                                off += (tag_size + 7u) & ~7u;
                                        }
                                }
                        }

                        {
                                const uint8_t *h = (const uint8_t *)rd_start;
                                int magic_ok = 0;
                                if (rd_size >= 4 && h[0] == 'h' && h[1] == 's' && h[2] == 'q' && h[3] == 's')
                                        magic_ok = 1;
                                else if (rd_size >= 6 && h[0] == '0' && h[1] == '7' && h[2] == '0' &&
                                                 h[3] == '7' && h[4] == '0' && (h[5] == '1' || h[5] == '2'))
                                        magic_ok = 1;
                                kprintf("initfs: GRUB module phys 0x%llx size %llu head %02x %02x %02x %02x %s\n",
                                                (unsigned long long)rd_start, (unsigned long long)rd_size,
                                                rd_size > 0 ? h[0] : 0, rd_size > 1 ? h[1] : 0,
                                                rd_size > 2 ? h[2] : 0, rd_size > 3 ? h[3] : 0,
                                                magic_ok ? "(ok)" : "(BAD magic — image may be corrupted)");
                        }

                        uint64_t identity_end = sysinfo_identity_usable_end(multiboot_info);
                        if (identity_end == 0) {
                                int reported_mb = sysinfo_ram_mb();
                                uint64_t reported = reported_mb > 0
                                        ? (uint64_t)reported_mb * 1024ULL * 1024ULL : 0x80000000ULL;
                                identity_end = reported < 0x80000000ULL ? reported : 0x80000000ULL;
                        }
                        uintptr_t safe_start = 0;
                        if (identity_end > (uint64_t)rd_size + (64ull * 1024ull * 1024ull)) {
                                /* Top of identity-mapped usable RAM, with a 16 MiB guard. */
                                uint64_t top = identity_end - (16ull * 1024ull * 1024ull);
                                uint64_t cand64 = (top - (uint64_t)rd_size) & ~((uint64_t)(2u * 1024u * 1024u) - 1ull);
                                /* Stay above user mmap window + 64MiB so heap has room below. */
                                uint64_t floor = (uint64_t)USER_STACK_TOP + (64ull * 1024ull * 1024ull);
                                if (cand64 >= floor && cand64 + (uint64_t)rd_size <= top) {
                                        int fb_hit = 0;
                                        if (fb_hi > fb_lo) {
                                                uint64_t a0 = cand64, a1 = cand64 + (uint64_t)rd_size;
                                                if (a0 < fb_hi && fb_lo < a1)
                                                        fb_hit = 1;
                                        }
                                        if (!fb_hit)
                                                safe_start = (uintptr_t)cand64;
                                }
                        }
                        /* Fallback: fixed high candidates (never the old STACK_TOP+32MiB slot). */
                        if (!safe_start) {
                                const uintptr_t candidates[] = {
                                        (uintptr_t)0x78000000u,
                                        (uintptr_t)0x70000000u,
                                        (uintptr_t)USER_STACK_TOP + (128u * 1024u * 1024u),
                                };
                                for (unsigned ci = 0; ci < sizeof(candidates) / sizeof(candidates[0]); ci++) {
                                        uintptr_t cand = candidates[ci];
                                        uintptr_t cand_end = 0;
                                        if (__builtin_add_overflow(cand, rd_size, &cand_end))
                                                continue;
                                        if ((uint64_t)cand_end + (16ull * 1024ull * 1024ull) > identity_end)
                                                continue;
                                        if (cand < (uintptr_t)USER_STACK_TOP + (64u * 1024u * 1024u))
                                                continue;
                                        if (fb_hi > fb_lo) {
                                                uint64_t a0 = (uint64_t)cand, a1 = (uint64_t)cand_end;
                                                if (a0 < fb_hi && fb_lo < a1)
                                                        continue;
                                        }
                                        safe_start = cand;
                                        break;
                                }
                        }
                        if (safe_start && (uintptr_t)rd_start != safe_start &&
                            (!bootmem_is_free(&bootmem, safe_start, safe_start + rd_size) ||
                             bootmem_reserve(&bootmem, safe_start, safe_start + rd_size) != 0))
                                safe_start = 0;
                        if (safe_start && (uintptr_t)rd_start != safe_start) {
                                memmove((void *)safe_start, (const void *)rd_start, rd_size);
                                uint8_t *bp = (uint8_t *)(uintptr_t)axon_boot_params_phys;
                                *(uint32_t *)(bp + LINUX_BOOTPARAM_OFF_RAMDISK_IMG) =
                                        (uint32_t)(uint64_t)safe_start;
                                *(uint32_t *)(bp + LINUX_BOOTPARAM_OFF_EXT_RD_IMG) =
                                        (uint32_t)((uint64_t)safe_start >> 32);
                                {
                                        const uint8_t *h = (const uint8_t *)safe_start;
                                        kprintf("initfs: relocated %llu bytes 0x%llx -> 0x%llx head %02x %02x %02x %02x\n",
                                                        (unsigned long long)rd_size,
                                                        (unsigned long long)rd_start,
                                                        (unsigned long long)safe_start,
                                                        h[0], h[1], h[2], h[3]);
                                }
                                if (fb_hi > fb_lo)
                                        kprintf("initfs: avoided GRUB fb [0x%llx..0x%llx)\n",
                                                        (unsigned long long)fb_lo, (unsigned long long)fb_hi);
                        } else if (fb_hi > fb_lo) {
                                uint64_t a0 = (uint64_t)rd_start, a1 = (uint64_t)rd_start + (uint64_t)rd_size;
                                if (a0 < fb_hi && fb_lo < a1)
                                        kprintf("initfs: WARNING ramdisk overlaps GRUB fb — image may be corrupted by console\n");
                        }
                }
        }

        /* Initialize heap EARLY. Initrd is parked near the top of RAM; the heap
         * fills [HEAP_ABOVE_USER .. initrd_start). Legacy low initrd still pushes
         * the heap to mods_end. */
        {
                uintptr_t heap_start = align_up_uintptr((uintptr_t)_end, 0x1000);
                uintptr_t rd_st = 0;
                size_t initrd_sz = 0;
                uintptr_t mods_end = 0;
                uintptr_t mods_end_aligned = 0;
                int initrd_high = 0;
                if (axon_boot_params_phys &&
                        linux_bootparams_ramdisk((const void *)(uintptr_t)axon_boot_params_phys,
                                                                         &rd_st, &initrd_sz) == 0 &&
                        initrd_sz > 0 && rd_st != 0) {
                        mods_end = rd_st + initrd_sz;
                        if (mods_end > rd_st)
                                mods_end_aligned = align_up_uintptr(mods_end, 0x1000);
                        /* High parking: above user window + 64MiB. */
                        if (rd_st >= (uintptr_t)USER_STACK_TOP + (64u * 1024u * 1024u))
                                initrd_high = 1;
                }
                const uintptr_t HEAP_MIN_START = (uintptr_t)(64u * 1024u * 1024u);
                const uintptr_t HEAP_ABOVE_USER =
                        (uintptr_t)USER_STACK_TOP + (16u * 1024u * 1024u);
                int ram_mb = sysinfo_ram_mb();
                uint64_t identity_end = sysinfo_identity_usable_end(multiboot_info);
                if (identity_end == 0) {
                        uint64_t reported = ram_mb > 0
                                ? (uint64_t)ram_mb * 1024ULL * 1024ULL : 0x80000000ULL;
                        identity_end = reported < 0x80000000ULL ? reported : 0x80000000ULL;
                }

                if (!initrd_high) {
                        /* Legacy: heap starts after a low/mid initrd. */
                        if (mods_end_aligned != 0 && mods_end_aligned > heap_start)
                                heap_start = mods_end_aligned;
                        if (heap_start < HEAP_MIN_START) {
                                uintptr_t want = HEAP_MIN_START;
                                if (mods_end_aligned != 0 && want < mods_end_aligned)
                                        want = mods_end_aligned;
                                if (heap_start < want)
                                        heap_start = want;
                        }
                        if (multiboot_magic == 0x36d76289u && mods_end_aligned == 0u) {
                                uintptr_t reloc_ceiling = (uintptr_t)AXON_MB2_MODULE_RELOC_CEIL;
                                if (heap_start < reloc_ceiling)
                                        heap_start = reloc_ceiling;
                        }
                } else {
                        /* High initrd: heap lives below it, above the user mmap window. */
                        heap_start = HEAP_ABOVE_USER;
                        if (heap_start < HEAP_MIN_START)
                                heap_start = HEAP_MIN_START;
                }

                size_t heap_size = 0;
                {
                        int raise_ok = 1;
                        if (identity_end > 0) {
                                if (identity_end < (uint64_t)HEAP_ABOVE_USER + (256ULL * 1024ULL * 1024ULL))
                                        raise_ok = 0;
                        }
                        if (raise_ok && !initrd_high) {
                                if (heap_start < HEAP_ABOVE_USER)
                                        heap_start = HEAP_ABOVE_USER;
                                if (mods_end_aligned != 0 && heap_start < mods_end_aligned)
                                        heap_start = mods_end_aligned;
                        } else if (raise_ok && initrd_high) {
                                if (heap_start < HEAP_ABOVE_USER)
                                        heap_start = HEAP_ABOVE_USER;
                        }
                }

                /* Select a real contiguous usable range for the object heap;
                 * the highest end in an E820 map does not imply no holes. */
                {
                        uint64_t chosen_start, chosen_end;
                        uint64_t floor = HEAP_MIN_START;
                        const uint64_t tls_cap = (uint64_t)USER_TLS_BASE - (1ULL << 20);
                        const size_t OBJECT_HEAP_MAX = ram_mb >= 6144
                                ? (2ULL * 1024ULL * 1024ULL * 1024ULL)
                                : ram_mb >= 4096
                                    ? (1536ULL * 1024ULL * 1024ULL)
                                    : (1024ULL * 1024ULL * 1024ULL);
                        if (floor < (uintptr_t)_end)
                                floor = align_up_uintptr((uintptr_t)_end, 0x1000);
                        if (bootmem_find_heap(&bootmem, heap_start, floor, tls_cap,
                                              HEAP_ABOVE_USER, &chosen_start,
                                              &chosen_end) != 0) {
                                kprintf("fatal: no usable RAM range for kernel heap\n");
                                for (;;) asm volatile("cli; hlt");
                        }
                        heap_start = (uintptr_t)chosen_start;
                        heap_size = (size_t)(chosen_end - chosen_start);
                        /* Keep a reasonable object heap, but let the frame pool
                         * grow with RAM rather than fixing it at 256 MiB. Low
                         * ranges cannot safely back frames: user mappings can
                         * replace those identity aliases in a task's CR3. */
                        heap_size = bootmem_heap_size(heap_start, heap_size,
                                                      HEAP_ABOVE_USER, OBJECT_HEAP_MAX);
                        if (bootmem_reserve(&bootmem, heap_start, heap_start + heap_size) != 0) {
                                kprintf("fatal: cannot reserve kernel heap\n");
                                for (;;) asm volatile("cli; hlt");
                        }
                        heap_init(heap_start, heap_size);
                        pmm_init(0, 0);
                        for (size_t i = 0; i < bootmem.count; i++) {
                                uintptr_t lo = (uintptr_t)bootmem.ranges[i].start;
                                uintptr_t hi = (uintptr_t)bootmem.ranges[i].end;
                                if (lo < HEAP_ABOVE_USER) lo = HEAP_ABOVE_USER;
                                if (lo < hi && pmm_add_range(lo, hi) != 0) {
                                        kprintf("fatal: cannot add usable PMM range\n");
                                        for (;;) asm volatile("cli; hlt");
                                }
                        }
                        kprintf("pmm: total %llu pages (%llu MiB), identity limit 4 GiB\n",
                                 (unsigned long long)pmm_total_pages(),
                                 (unsigned long long)(pmm_total_pages() / 256u));
                        kprintf("bootmem: unused below frame pool: %llu MiB (user identity overlap)\n",
                                (unsigned long long)(bootmem_free_bytes(&bootmem, 0,
                                                                        HEAP_ABOVE_USER) >> 20));
                }
                if (initrd_sz > 0 && (uint64_t)heap_size < (128ULL * 1024ULL * 1024ULL))
                        kprintf("warning: heap %llu MiB may be tight with initfs %llu MiB — increase VM RAM\n",
                                        (unsigned long long)(heap_size / (1024ULL * 1024ULL)),
                                        (unsigned long long)(initrd_sz / (1024ULL * 1024ULL)));
                if (heap_size < (128ULL * 1024ULL * 1024ULL))
                        kprintf("warning: kernel heap only %llu MiB after user-VA split — increase VM RAM (docker needs ≥2GiB)\n",
                                        (unsigned long long)(heap_size / (1024ULL * 1024ULL)));
                if (user_vma_init() != 0) {
                        kprintf("fatal: unable to allocate global VMA table\n");
                        for (;;) asm volatile("cli; hlt");
                }
                kprintf("Kernel starting... heap_start: %p heap_size=%llu heap_total=%llu heap_base=%p ram_mb=%d kernel_end: %p initrd: %p..%p\n",
                                (void*)heap_start,
                                (unsigned long long)heap_size,
                                (unsigned long long)heap_total_bytes(),
                                (void*)heap_base_addr(),
                                sysinfo_ram_mb(),
                                (void*)(uintptr_t)_end,
                                (void*)(uintptr_t)rd_st,
                                (void*)(uintptr_t)mods_end);
                boot_brk(0x3E);
                /* Default 8x16 until VFS/console.pf2 (or explicit pf2 load). */
                font_init_default();
                boot_brk(0x4C);
                /* Built-in box-drawing/identity map so UTF-8 never smears trash. */
                con_unimap_default_only();
                boot_brk(0x4D);
        }

        gdt_init();
        boot_brk(0x4E);
        smp_init(multiboot_magic, multiboot_info);
        boot_brk(0x4F);
        boot_brk(0x50);

        /* Per-CPU IST1 stacks for Double Fault (avoids triple-fault when SMP is enabled). */
        {
                const size_t DF_STACK_SIZE = 16 * 1024;
                int ndf = smp_have_acpi_cpu_topology() ? smp_cpu_count() : SMP_MAX_CPUS;
                if (ndf < 1)
                        ndf = 1;
                if (ndf > SMP_MAX_CPUS)
                        ndf = SMP_MAX_CPUS;
                for (int i = 0; i < ndf; i++) {
                        void *df_stack = kmalloc(DF_STACK_SIZE + 16);
                        if (df_stack) {
                                uintptr_t top = (uintptr_t)df_stack + DF_STACK_SIZE + 16;
                                uintptr_t df_top = align_up_uintptr(top, 16);
                                tss_set_ist_for_cpu(i, 1, (uint64_t)df_top);
                                devel_printf("Set kernel DF IST1 for cpu %d at %p.\n", i,
                                                         (void *)(uintptr_t)df_top);
                        } else {
                                kprintf("Failed to allocate DF IST stack for cpu %d (warning)\n", i);
                        }
                }
        }
        boot_brk(0x51);
        int vbe_init = 0;
        /* Initialize VBE framebuffer console after heap is available */
        if (multiboot_info != 0) {
                if (vbe_init_from_multiboot(multiboot_magic, multiboot_info)) {
                        if (vbe_is_available()) {
                                uint32_t w = vbe_get_width();
                                uint32_t h = vbe_get_height();
                                uint32_t p = vbe_get_pitch();
                                uint32_t b = vbe_get_bpp();
                                if (vbefb_init(w, h, p, b) == 0) {
                                        kprintf("vbe: framebuffer initialized %ux%u@%u\n", (unsigned)w, (unsigned)h, (unsigned)b);
                                        vbe_init = 1;
                                } else {
                                        kprintf("vbe: framebuffer init failed\n");
                                        vbe_init = 0;
                                }
                        }
                } else {
                        kprintf("vbe: init_from_multiboot returned error\n");
                        vbe_init = 0;
                }
        }

        idt_init();
        pic_init();
        pit_init();
        boot_brk(0x62);

        mmio_init();
        ramfs_register();
        /* Create /dev in ramfs before initfs so it is always visible in ls / and before getty runs */
#ifdef EXT2_SUPPORT
        ext2_register();
#endif
        squashfs_register();
        overlayfs_register();
        boot_brk(0x63);

        /* sysfs, procfs, devfs mount — only via SYS_mount from userspace (e.g. init) */

        klog_init(); // for logging into /var/log/kernel file
        boot_brk(0x64);
        klogprintf(OS_NAME " v" OS_VERSION ".\n");
        sysinfo_print_platform();
        sysinfo_print_dmi();
        sysinfo_print_e820(multiboot_magic, multiboot_info);
        if (vbe_is_available() == 1) klogprintf("screen: Set mode: %ux%u@%u.\n", vbe_get_width(), vbe_get_height(), vbe_get_bpp());
        else klogprintf("screen: Set VGA+ 80x25 16 colors\n");

        /* ACPI fixed-feature power button (SCI). Best-effort: do not fail boot on errors. */
        (void)acpi_powerbtn_init(multiboot_magic, multiboot_info);
        
        apic_init();
        apic_timer_init();
        idt_set_handler(APIC_TIMER_VECTOR, apic_timer_handler);

        syscall_init();/* syscall (int 0x80) initialization */
        boot_brk(0x65);
        
#if defined(AXON_EXPERIMENTAL_DIRECT_MAP) && AXON_EXPERIMENTAL_DIRECT_MAP && defined(AXON_VTE_TRACE) && AXON_VTE_TRACE
        qemu_debug_printf("high-map-stage: paging-init\n");
#endif
        paging_init();
#if defined(AXON_EXPERIMENTAL_DIRECT_MAP) && AXON_EXPERIMENTAL_DIRECT_MAP
        /* BSP only: paging_init enabled NXE; no task CR3 or AP exists yet.
         * mm_kernel() may already have captured this same bootstrap root. */
        if (direct_map_boot_install(multiboot_magic,
                                    (const void *)(uintptr_t)multiboot_info) != 0)
                kprintf("direct-map: experimental install failed; disabled\n");
        else
                kprintf("direct-map: experimental supervisor map installed; high RAMFS pool %llu pages; PMM unchanged\n",
                        (unsigned long long)ramfs_high_page_free_pages());
#endif
        boot_brk(0x66);

#if defined(AXON_EXPERIMENTAL_EARLY_SCHED) && AXON_EXPERIMENTAL_EARLY_SCHED
        /* Test Linux-like ordering without changing the production boot path.
         * Finalize the APIC map before thread_init sizes the idle-thread set. */
        smp_finalize_topology(multiboot_magic, multiboot_info);
        thread_init();
#endif
        // Enabling interrupts
        asm volatile("sti");
        boot_brk(0x67);
        /* Recalibrate after STI when PIT ticks are guaranteed to progress. */
        apic_timer_calibrate();
        /* TSC vs PIT while IRQ0 still drives timer_ticks (before APIC-only timekeeping). */
        klog_calibrate_tsc();

        /* Enable APIC timer if it behaves sanely; otherwise keep PIT.
           Real hardware can hang or run at wildly wrong rate with bad APIC calibration. */
        /*
         * Bring up LAPIC timekeeping against the still-running PIT, refine the
         * period so wall time is accurate, then switch off IRQ0. Linux commonly
         * uses HZ=250; higher rates only amplify our still-heavy IRQ handler.
         */
        const uint32_t apic_hz = 250u;
        apic_timer_start(apic_hz);
        if (!sysinfo_is_hypervisor() && !apic_timer_uses_tsc_deadline()) {
                kprintf("APIC: no usable TSC-deadline on bare metal; keeping PIT at 250 Hz\n");
                apic_timer_stop();
        } else {
                uint32_t measured = apic_timer_refine(apic_hz, 200u);
                int apic_ok = (measured >= apic_hz / 4u && measured <= apic_hz * 4u);
                if (apic_ok) {
                        /* Converge count while PIT is still the wall reference. */
                        for (int pass = 0; pass < 3; pass++) {
                                measured = apic_timer_refine(apic_hz, 120u);
                                uint32_t err = (measured > apic_hz) ? (measured - apic_hz)
                                                                                                        : (apic_hz - measured);
                                if (err * 100u <= apic_hz) /* within 1% */
                                        break;
                        }
                        pit_disable();
                        pic_mask_irq(0);
                        /* Confirm IRQs still arrive; otherwise fall back to PIT. */
                        uint64_t t0 = apic_timer_ticks;
                        if (klog_tsc_per_us) {
                                uint64_t wait_start = time_monotonic_us();
                                while (apic_timer_ticks == t0 &&
                                           time_monotonic_us() - wait_start < 50000u)
                                        asm volatile("pause" ::: "memory");
                        } else {
                                for (volatile uint64_t i = 0;
                                         i < 10000000u && apic_timer_ticks == t0; i++)
                                        asm volatile("pause" ::: "memory");
                        }
                        if (apic_timer_ticks == t0) {
                                kprintf("APIC: no ticks after switch, falling back to PIT\n");
                                apic_timer_stop();
                                pic_unmask_irq(0);
                                pit_init();
                        } else {
                                /*
                                 * Linux keeps clockevent programming separate
                                 * from the clocksource. The count was already
                                 * converged against PIT; never rescale it again
                                 * from TSC after IRQ0 has been disabled.
                                 */
                                apic_timer_state.frequency = apic_hz;
                                timer_frequency = apic_hz;
                                /* The clocksource is still the same TSC:
                                 * switching clockevents needs no new epoch. */
                                kprintf("APIC: clockevent live at %u Hz; TSC clocksource active\n",
                                        apic_hz);
                        }
                } else {
                        kprintf("APIC: unstable (measured %u Hz), using PIT\n", measured);
                        apic_timer_stop();
                }
        }

        kprintf("boot: post-timer (smp/pci/threads/initfs)...\n");
        /* Linux timekeeping_init(): snapshot RTC against the monotonic clock. */
        timekeeping_init();
#if !defined(AXON_EXPERIMENTAL_EARLY_SCHED) || !AXON_EXPERIMENTAL_EARLY_SCHED
        smp_finalize_topology(multiboot_magic, multiboot_info);
#endif

        pci_init();
        pci_dump_devices();
        intel_chipset_init();
        usb_init();

        /* Keep NIC driver non-intrusive until full net stack is wired.
           This avoids affecting boot stability on machines where NIC init timing is sensitive. */
#if !defined(AXON_EXPERIMENTAL_EARLY_SCHED) || !AXON_EXPERIMENTAL_EARLY_SCHED
        thread_init();
#endif
        syscall_start_init_monitor();
        smp_boot_aps();
 
        iothread_init();

        // POSIX user subsystem
        user_init();

        // Registering all disk file systems
#ifdef FAT32_SUPPORT
        fat32_register();
#endif
#ifdef MINIX_SUPPORT
        minix_register();
#endif
#ifdef ISO9660_SUPPORT
        isofs_register();
#endif

        if (e1000_init() != 0) {
                klogprintf("net: e1000 not found\n");
        } else {
                if (syscall_net_preinit() != 0)
                        klogprintf("net: failed to register eth0\n");
        }

        kprintf("boot: mounting initfs...\n");
        /* If an initfs module was provided by the bootloader, unpack it into ramfs */
        int r = initfs_process_linux_bootparams(axon_boot_params_phys);
        if (r == 0) {
                klogprintf("initfs: unpacked successfully\n");
                initfs_debug_list_vfs();
                struct stat st;
                if (vfs_stat("/linuxrc", &st) == 0)
                        klogprintf("initfs: /linuxrc present\n");
                else if (vfs_stat("/init", &st) == 0)
                        klogprintf("initfs: /init present\n");
                else if (vfs_stat("/sbin/init", &st) == 0)
                        klogprintf("initfs: /sbin/init present\n");
                else if (vfs_stat("/bin/init", &st) == 0)
                        klogprintf("initfs: /bin/init present\n");
                else
                        kprintf("initfs: warning: no init (/linuxrc,/init,/sbin/init,/bin/init) found\n");
        } else {
                klogprintf_level(KLOG_ERR, "initfs: error: failed, code: %d\n", r);
                /* A disk-root boot deliberately omits the initfs module; the
                 * temporary ramfs root is enough until ext2 takes over /. */
                if (!axon_root_dev[0])
                        for (;;);
                klogprintf("boot: no initfs; using temporary ramfs root for disk boot\n");
        }
#if defined(AUTOFS_CONTROL_DEVICE) && AUTOFS_CONTROL_DEVICE
        if (mount_deferred_start() != 0)
                klogprintf("autofs: unable to start mount reaper\n");
#endif
        /* register devfs and mount at /dev so /dev/tty0, /dev/console etc. exist before init/getty */
        if (devfs_register() == 0) {
                klogprintf("devfs: registering devfs\n");
                if (devfs_mount("/dev") == 0) {
                        klogprintf("devfs: mounted at /dev\n");
                        scsi_init();
                        ata_dma_init();
                        (void)pvscsi_init();
                        (void)mptspi_init();
                        (void)nvme_init();
                        {
                                int n = devfs_block_count();
                                klogprintf("List of block devices: %d\n", n);
                                for (int i = 0; i < n; i++) {
                                        char name[64];
                                        int did = -1;
                                        uint32_t secs = 0;
                                        if (devfs_block_get(i, name, sizeof(name), &did, &secs) == 0)
                                                klogprintf("  /dev/%s disk_id=%d sectors=%u\n", name, did, (unsigned)secs);
                                }
                        }
                        klogprintf("boot: post-block-devices (klog/usb/fb/ps2)\n");
                        klog_sync_varlog();
                        (void)usb_publish_devfs_nodes();
                }
                /* initialize stdio fds for current thread (main) */
                struct fs_file *console = devfs_open_direct("/dev/console");
                if (console) {
                        /* allocate fd slots for main thread using helper to manage refcounts */
                        int fd0 = thread_fd_alloc(console);
                        if (fd0 >= 0) {
                                /* ensure we have fd 0..2 set; if not, duplicate */
                                        thread_t* t = thread_current();
                                        if (t) {
                                        if (fd0 != 0) { /* move to 0 */
                                                if (t->fds[0]) {
                                                        struct fs_file *old = t->fds[0];
                                                        t->fds[0] = NULL;
                                                        fs_file_fd_close(old);
                                                        fs_file_free(old);
                                                }
                                                t->fds[0] = t->fds[fd0];
                                                t->fds[fd0] = NULL;
                                        }
                                        if (!t->fds[1]) { t->fds[1] = t->fds[0]; if (t->fds[1]) { t->fds[1]->refcount++; fs_file_fd_open(t->fds[1]); } }
                                        if (!t->fds[2]) { t->fds[2] = t->fds[0]; if (t->fds[2]) { t->fds[2]->refcount++; fs_file_fd_open(t->fds[2]); } }
                                }
                        } else {
                                fs_file_free(console);
                        }
                }
        } else {
                klogprintf("devfs: failed to register\n");
        }
#if defined(AUTOFS_FS) && AUTOFS_FS
        if (axon_autofs_register() != 0)
                klogprintf("autofs: unable to register filesystem/control device\n");
#endif
        /* Module init may register real devices, so devfs must exist first. */
        kmod_init();
        /* Fbcon before long PCI/disk logs: otherwise klog uses VGA 80x25 and lines wrap ~66 chars with timestamps. */
        if (vmwgfx_kernel_init() == 0) {
                devfs_tty_realloc_for_console();
                boot_logo_show();
                klogprintf("video: vmwgfx fbcon enabled early (wide console)\n");
        } 
#ifdef DRIVER_CIRRUS
        if (cirrus_kernel_init() == 0) {
                devfs_tty_realloc_for_console();
                boot_logo_show();
                klogprintf("video: cirrus fbcon enabled early\n");
        }
#endif
#ifdef DRIVER_INTEL
	/* Intel HD Graphics (Gen6/7): adopt the firmware pipe + own the plane.
	 * Runs later than VBE console so the boot text is already painted.
	 * Off by default (config.cfg DRIVER_INTEL=n): on real SNB hardware a
	 * misread BSM/GTT geometry can hang the display engine and reset the
	 * machine — enable deliberately only after the board is verified. */
	boot_brk(0x41);
	int icr = intel_kernel_init();
	boot_brk(0x45);
	if (icr == 0) {
		klogprintf("video: Intel i915-class fbdev enabled\n");
	}
#endif

        /* Linux device_initcall: i8042/input before userspace /etc synthesis. */
        ps2_keyboard_init();
        ps2_mouse_init();
        /* Linux input_register_device → evdev: /dev/input/eventN for libinput/SDL. */
        evdev_init();
        /* Minimal fallback accounts for images without account databases.
         * Never replace packaged accounts, group IDs, or password hashes. */
        (void)ramfs_mkdir("/etc");
        (void)ramfs_mkdir("/root");
        (void)ramfs_mkdir("/home");
        static const char root_passwd_line[] =
                "root:x:0:0:root:/root:/bin/sh\n";
        const size_t root_passwd_len = sizeof(root_passwd_line) - 1;
        (void)boot_seed_file_if_missing("/etc/passwd", root_passwd_line, root_passwd_len, 0644);
        /* Member lists required: BusyBox id(1) getgrouplist fails on "root:x:0:".
         * Include Linux base groups OpenRC checkpath expects (uucp for /run/lock). */
        static const char root_group_line[] =
                "root:x:0:root\n"
                "daemon:x:1:\n"
                "bin:x:2:\n"
                "sys:x:3:\n"
                "adm:x:4:\n"
                "tty:x:5:\n"
                "disk:x:6:\n"
                "lp:x:7:\n"
                "mail:x:8:\n"
                "news:x:9:\n"
                "uucp:x:10:\n"
                "man:x:12:\n"
                "proxy:x:13:\n"
                "kmem:x:15:\n"
                "dialout:x:20:\n"
                "fax:x:21:\n"
                "voice:x:22:\n"
                "cdrom:x:24:\n"
                "floppy:x:25:\n"
                "tape:x:26:\n"
                "sudo:x:27:\n"
                "audio:x:29:\n"
                "dip:x:30:\n"
                "www-data:x:33:\n"
                "backup:x:34:\n"
                "operator:x:37:\n"
                "list:x:38:\n"
                "irc:x:39:\n"
                "src:x:40:\n"
                "shadow:x:42:\n"
                "utmp:x:43:\n"
                "video:x:44:\n"
                "sasl:x:45:\n"
                "plugdev:x:46:\n"
                "messagebus:x:101:\n"
                "nogroup:x:65534:\n";
        const size_t root_group_len = sizeof(root_group_line) - 1;
        (void)boot_seed_file_if_missing("/etc/group", root_group_line, root_group_len, 0644);
        /* adduser expects /etc/shadow to exist and appends entries with O_APPEND. */
        {
                /* A bare-image fallback must not create a passwordless root. */
                static const char root_shadow[] =
                        "root:!:0:0:99999:7:::\n";
                (void)boot_seed_file_if_missing("/etc/shadow", root_shadow, sizeof(root_shadow) - 1, 0600);
        }
        /* adduser/addgroup may readlink /etc/gshadow; create minimal file. */
        {
                static const char root_gshadow[] =
                        "root:!::\n";
                (void)boot_seed_file_if_missing("/etc/gshadow", root_gshadow, sizeof(root_gshadow) - 1, 0600);
        }
        (void)ramfs_mkdir("/var");
        /* Do NOT mkdir /var/run — squashfs has /var/run -> /run. mkdir on overlay
         * upper would shadow that symlink and break Linux /var/run semantics. */
        (void)ramfs_mkdir("/var/log");  /* ensure exists for wtmp (klog also creates it) */
        (void)ramfs_mkdir("/var/log/nginx");
        (void)ramfs_mkdir("/srv");
        (void)ramfs_mkdir("/srv/www");
        /* Service configuration and site contents belong to userspace. */
        /* Linux: /run is a tmpfs (often already mounted by initramfs). Pre-mount so
         * OpenRC mountinfo -q /run succeeds and init.sh skips fstabinfo/mount.
         * Never mkdir /var/run — squashfs ships /var/run -> /run.
         * Final verify + remount happens after /proc is up (see below). */
        (void)ramfs_mkdir("/run");
        if (tmpfs_mount("/run") != 0)
                klogprintf("boot: warning: failed to mount tmpfs on /run (will retry)\n");
        else
                klogprintf("boot: tmpfs mounted on /run\n");
        /* systemd-journald.socket binds AF_UNIX paths under here before
         * systemd-tmpfiles runs. Provide the parent eagerly so early sysinit
         * services can connect their stdout/stderr to the journal socket. */
        (void)ramfs_mkdir("/run/systemd");
        (void)ramfs_mkdir("/run/systemd/journal");
        (void)ramfs_mkdir("/run/systemd/netif");
        (void)ramfs_mkdir("/run/systemd/netif/links");
        (void)ramfs_mkdir("/run/systemd/netif/leases");
        {
                uid_t uid;
                gid_t gid;
                if (boot_lookup_passwd_ids("systemd-network", &uid, &gid) == 0) {
                        (void)ramfs_chown("/run/systemd/netif", uid, gid);
                        (void)ramfs_chown("/run/systemd/netif/links", uid, gid);
                        (void)ramfs_chown("/run/systemd/netif/leases", uid, gid);
                        (void)ramfs_chmod("/run/systemd/netif", 0755);
                        (void)ramfs_chmod("/run/systemd/netif/links", 0755);
                        (void)ramfs_chmod("/run/systemd/netif/leases", 0755);
                } else {
                        klogprintf("boot: systemd-network passwd entry unavailable; keeping netif dirs root-owned\n");
                }
        }
        /* dbus.socket starts before tmpfiles and requires this parent. */
        (void)ramfs_mkdir("/run/dbus");
        (void)ramfs_mkdir("/run/lock");
        (void)ramfs_chmod("/run/lock", 01777);
        (void)ramfs_mkdir("/run/openrc");
        /* opkg state must live on a writable upper/tmpfs. Keeping it below
         * squashfs /var made libarchive fail creating control/list files. */
        (void)ramfs_mkdir("/run/opkg");
        (void)ramfs_mkdir("/run/opkg/lists");
        (void)ramfs_mkdir("/run/opkg/info");
        (void)ramfs_mkdir("/run/opkg/cache");
        {
                struct fs_file *status = fs_create_file("/run/opkg/status");
                if (!status)
                        status = fs_open("/run/opkg/status");
                if (status)
                        fs_file_free(status);
        }
        /* Live image: squashfs bytes already mapped — export for `cp` to disk.
         * Kernel ELF is still on the ISO (mount -t iso9660 /dev/sr0). */
        (void)ramfs_mkdir("/run/live");
        {
                const void *img = NULL;
                size_t sz = 0;
                if (squashfs_get_image(&img, &sz) == 0 && img && sz > 0) {
                        if (ramfs_create_borrowed_file("/run/live/initfs.sfs", img, sz) == 0)
                                klogprintf("boot: /run/live/initfs.sfs (%zu bytes)\n", sz);
                        else
                                klogprintf("boot: warning: failed to export /run/live/initfs.sfs\n");
                }
        }
        {
                struct stat st;
                if (vfs_lstat("/var/run", &st) != 0)
                        (void)ramfs_symlink("/var/run", "/run");
                if (vfs_lstat("/var/lock", &st) != 0)
                        (void)ramfs_symlink("/var/lock", "/run/lock");
        }

        /* Linux /etc/fstab — OpenRC fstabinfo --mount /proc|/run uses this. */
        {
                static const char fstab[] =
                        "# <file system>\t<mount point>\t<type>\t<options>\t\t<dump>\t<pass>\n"
                        "proc\t\t/proc\t\tproc\tdefaults\t\t0\t0\n"
                        "sysfs\t\t/sys\t\tsysfs\tdefaults\t\t0\t0\n"
                        "devtmpfs\t/dev\t\tdevtmpfs\tmode=0755\t\t0\t0\n"
                        "tmpfs\t\t/run\t\ttmpfs\tmode=0755,nosuid,nodev\t0\t0\n"
                        "tmpfs\t\t/tmp\t\ttmpfs\tmode=1777,nosuid,nodev\t0\t0\n"
                        "tmpfs\t\t/dev/shm\ttmpfs\tmode=1777,nosuid,nodev\t0\t0\n";
                (void)boot_seed_file_if_missing("/etc/fstab", fstab, sizeof(fstab) - 1, 0644);
        }
        /* Do not create /etc/conf.d/rc — OpenRC 0.53 warns and wants rc.conf only. */
        (void)fs_unlink("/etc/conf.d/rc");
        /* Linux fstab: tmpfs on /tmp (mode=1777).  tmux realpath($TMUX_TMPDIR:/tmp/)
         * and mkdir /tmp/tmux-<uid> mode 0700 require a real sticky world-writable
         * tmp — not an overlay merged dir with fake 0755. */
        (void)ramfs_mkdir("/tmp");
        if (tmpfs_mount("/tmp") != 0)
                klogprintf("boot: warning: failed to mount tmpfs on /tmp\n");
        else
                klogprintf("boot: tmpfs mounted on /tmp\n");
        /* Linux POSIX shm: shm_open() creates files under /dev/shm. Without a
         * writable tmpfs here, postgres initdb dies on posix_fallocate ENOSYS
         * after opening the stub devfs directory. */
        if (tmpfs_mount("/dev/shm") != 0)
                klogprintf("boot: warning: failed to mount tmpfs on /dev/shm\n");
        else {
                (void)ramfs_chmod("/dev/shm", 01777);
                klogprintf("boot: tmpfs mounted on /dev/shm\n");
        }
        (void)ramfs_mkdir("/var/tmp");
        /* Materialize apt/dpkg dirs in the ramfs upper. squashfs already has
         * them, but overlay_mkdir treats a lower-only dir as EEXIST and
         * CreateDirectory then skips mkdir -p. Without an upper parent,
         * mkstemp(/var/cache/apt/srcpkgcache.bin.XXXXXX) is ENOENT. */
        {
                static const char *const apt_dirs[] = {
                        "/var/lib",
                        "/var/lib/apt",
                        "/var/lib/apt/lists",
                        "/var/lib/apt/lists/partial",
                        "/var/lib/apt/periodic",
                        "/var/lib/dpkg",
                        "/var/lib/dpkg/updates",
                        "/var/lib/dpkg/info",
                        "/var/cache",
                        "/var/cache/apt",
                        "/var/cache/apt/archives",
                        "/var/cache/apt/archives/partial",
                        "/var/log/apt",
                };
                for (unsigned i = 0; i < sizeof(apt_dirs) / sizeof(apt_dirs[0]); i++)
                        (void)ramfs_mkdir(apt_dirs[i]);
        }
        /* dpkg looks up ldconfig on PATH (/usr/sbin, /sbin). Binary comes from
         * initfs; here we only write ld.so.conf and usr-merge the name. */
        {
                struct stat st;
                (void)ramfs_mkdir("/etc/ld.so.conf.d");
                static const char ldconf[] = "include /etc/ld.so.conf.d/*.conf\n";
                static const char libc_conf[] =
                        "# libc default configuration\n"
                        "/usr/local/lib\n";
                static const char multi[] =
                        "# Multiarch support\n"
                        "/usr/local/lib/x86_64-linux-gnu\n"
                        "/lib/x86_64-linux-gnu\n"
                        "/usr/lib/x86_64-linux-gnu\n";
                (void)boot_seed_file_if_missing("/etc/ld.so.conf", ldconf,
                                                sizeof(ldconf) - 1, 0644);
                (void)boot_seed_file_if_missing("/etc/ld.so.conf.d/libc.conf", libc_conf,
                                                sizeof(libc_conf) - 1, 0644);
                (void)boot_seed_file_if_missing("/etc/ld.so.conf.d/x86_64-linux-gnu.conf",
                                                multi, sizeof(multi) - 1, 0644);
                if (vfs_stat("/usr/sbin/ldconfig", &st) == 0) {
                        (void)fs_chmod("/usr/sbin/ldconfig", S_IFREG | 0755);
                        if (vfs_stat("/sbin/ldconfig", &st) != 0) {
                                (void)ramfs_mkdir("/sbin");
                                (void)ramfs_symlink("/sbin/ldconfig", "/usr/sbin/ldconfig");
                        }
                }
        }
        /* Materialize /mnt in overlay upper so mkdir /mnt/foo works without -p races. */
        (void)ramfs_mkdir("/mnt");
        (void)fs_chmod("/tmp", S_IFDIR | 01777);
        (void)fs_chmod("/var/tmp", S_IFDIR | 01777);
        /* /var/log/wtmp: login history for last(1). Empty at boot; login appends utmp records. */
        {
                struct fs_file *wf = fs_create_file("/var/log/wtmp");
                if (!wf) wf = fs_open("/var/log/wtmp");
                if (wf) fs_file_free(wf);
        }
        /* BusyBox init / login expect /var/run/utmp (ENOENT after openrc death). */
        {
                struct fs_file *uf = fs_create_file("/var/run/utmp");
                if (!uf) uf = fs_open("/var/run/utmp");
                if (uf) fs_file_free(uf);
        }
        {
                /* nostdlib libnss_dns: glibc apt getaddrinfo needs "dns" here.
                 * CONFIGURE_NET_START was never defined, so this used to be skipped
                 * and glibc fell back to its compiled-in hosts: files dns anyway. */
                static const char nsswitch[] =
                        "passwd: files\n"
                        "group: files\n"
                        "shadow: files\n"
                        "gshadow: files\n"
                        "hosts: files dns\n"
                        "networks: files\n"
                        "protocols: files\n"
                        "services: files\n"
                        "ethers: files\n"
                        "rpc: files\n"
                        "netgroup: files\n";
                (void)boot_seed_file_if_missing("/etc/nsswitch.conf", nsswitch, sizeof(nsswitch) - 1, 0644);
        }
        /* Preserve an image-provided resolver, including a dangling symlink to
         * a runtime file that systemd-resolved will create after boot. */
        {
                static const char resolv_fallback[] =
                        "options timeout:2 attempts:5 single-request-reopen\n"
                        "nameserver 10.0.2.3\n"
                        "nameserver 1.1.1.1\n";
                (void)boot_seed_file_if_missing("/etc/resolv.conf", resolv_fallback,
                                               sizeof(resolv_fallback) - 1, 0644);
        }
        /*
         * Entware glibc is configured with /opt/etc as sysconfdir, while
         * native AxonOS/BusyBox follows Linux's /etc. Share the authoritative
         * NSS databases so both libcs resolve exactly the same users/groups.
         */
        {
                static const struct {
                        const char *compat;
                        const char *native;
                } nss_compat[] = {
                        { "/opt/etc/passwd",       "/etc/passwd" },
                        { "/opt/etc/group",        "/etc/group" },
                        { "/opt/etc/shadow",       "/etc/shadow" },
                        { "/opt/etc/gshadow",      "/etc/gshadow" },
                        { "/opt/etc/hosts",         "/etc/hosts" },
                        { "/opt/etc/resolv.conf",   "/etc/resolv.conf" },
                };
                for (size_t i = 0; i < sizeof(nss_compat) / sizeof(nss_compat[0]); i++) {
                        (void)fs_unlink(nss_compat[i].compat);
                        if (overlayfs_symlink(nss_compat[i].compat, nss_compat[i].native) != 0)
                                kprintf("boot: warning: cannot create NSS compatibility link %s\n",
                                        nss_compat[i].compat);
                }
        }
        {
                static const char entware_nsswitch[] =
                        "passwd: files\n"
                        "shadow: files\n"
                        "group: files\n"
                        "hosts: files dns\n"
                        "networks: files\n"
                        "protocols: files\n"
                        "services: files\n";
                struct fs_file *nf = fs_create_file("/opt/etc/nsswitch.conf");
                if (!nf) nf = fs_open("/opt/etc/nsswitch.conf");
                if (nf) {
                        (void)vfs_ftruncate(nf, 0);
                        fs_write(nf, entware_nsswitch, sizeof(entware_nsswitch) - 1, 0);
                        fs_file_free(nf);
                }
        }
        {
                static const char hosts_min[] = "127.0.0.1\tlocalhost\n";
                (void)fs_unlink("/etc/hosts");
                struct fs_file *hf = fs_create_file("/etc/hosts");
                if (!hf) hf = fs_open("/etc/hosts");
                if (hf) {
                        fs_write(hf, hosts_min, sizeof(hosts_min) - 1, 0);
                        fs_file_free(hf);
                }
        }
        /* glibc resolver trad: order hosts then DNS; avoids surprise open(2) ENOENT on some setups. */
        {
                static const char host_conf[] = "order hosts,bind\nmulti on\n";
                (void)fs_unlink("/etc/host.conf");
                struct fs_file *cf = fs_create_file("/etc/host.conf");
                if (!cf) cf = fs_open("/etc/host.conf");
                if (cf) {
                        fs_write(cf, host_conf, sizeof(host_conf) - 1, 0);
                        fs_file_free(cf);
                }
        }
                syscall_net_ensure_resolv();
        ramfs_install_libnss_dns();
        /*
         * Debian /etc/services lists http 80/tcp. glibc nss_files + that file
         * makes apt GetSrvRecords succeed and then res_nquery hangs in
         * DNS-over-TCP before "Connecting to". Keep domain only.
         */
        {
                static const char services[] =
                        "# AxonOS: no http/https — see ramfs_install_libnss_dns comment.\n"
                        "domain\t53/tcp\n"
                        "domain\t53/udp\n";
                (void)fs_unlink("/etc/services");
                struct fs_file *sf = fs_create_file("/etc/services");
                if (!sf) sf = fs_open("/etc/services");
                if (sf) {
                        (void)vfs_ftruncate(sf, 0);
                        fs_write(sf, services, sizeof(services) - 1, 0);
                        fs_file_free(sf);
                }
        }
        /* Linux: load_system_certificate_list + integrity_load_keys before PID 1. */
        boot_load_system_certs();

        /* Programs (mount, sh) open /etc/localtime. Keep a packaged timezone
         * from initfs; create an empty placeholder only when it is absent. */
        {
                struct fs_file *lt = fs_open("/etc/localtime");
                if (lt) {
                        fs_file_free(lt);
                } else {
                        lt = fs_create_file("/etc/localtime");
                        if (lt) fs_file_free(lt);
                }
        }
        /* /etc/profile: login shells (getty→login→sh -l). ramfs_write_blob
         * ramfs_remove()s first so a leftover overlay whiteout cannot hide PS1. */
        {
                static const char profile[] =
                        "export PATH=/opt/bin:/opt/sbin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\n"
                        "export TERM=linux\n"
                        "export USER=root\n"
                        "export LOGNAME=root\n"
                        "export HOME=/root\n"
                        "export LANG=C.UTF-8\n"
                        "export LC_ALL=C.UTF-8\n"
                        "export LOCPATH=/usr/lib/locale\n"
                        "export TERMINFO_DIRS=/usr/share/terminfo\n"
                        "export PS1='\\w \\$ '\n"
                        "export OPENSSL_CONF=/etc/ssl/openssl.cnf\n"
                        "export SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt\n"
                        "export SSL_CERT_DIR=/etc/ssl/certs\n"
                        "for _f in /etc/profile.d/*.sh; do [ -r \"$_f\" ] && . \"$_f\"; done\n"
                        "unset _f\n";
                if (ramfs_write_blob("/etc/profile", profile, sizeof(profile) - 1) != 0)
                        kprintf("boot: /etc/profile write failed\n");
        }
        /* Debian glibc defaults to C.UTF-8 when LANG is unset. Without
         * /usr/lib/locale/C.UTF-8, fnmatch walks a collate table of file
         * offsets and #GPs (apt install). Built-in C locale needs no files.
         * BusyBox login clearenv(); ~/.profile is sourced after /etc/profile. */
        {
                static const char loc[] = "LANG=C.UTF-8\nLC_ALL=C.UTF-8\nLOCPATH=/usr/lib/locale\nTERMINFO_DIRS=/usr/share/terminfo\n";
                static const char rprofile[] =
                        "export LANG=C.UTF-8\n"
                        "export LC_ALL=C.UTF-8\n"
                        "export LOCPATH=/usr/lib/locale\n"
                        "export TERMINFO_DIRS=/usr/share/terminfo\n"
                        "export PS1='[\\u@\\h \\W]\\$ '\n";
                static const char locsh[] = "export LANG=C.UTF-8\nexport LC_ALL=C.UTF-8\nexport LOCPATH=/usr/lib/locale\nexport TERMINFO_DIRS=/usr/share/terminfo\n";
                (void)ramfs_mkdir("/etc/default");
                (void)ramfs_mkdir("/root");
                (void)ramfs_mkdir("/etc/profile.d");
                if (ramfs_write_blob("/etc/environment", loc, sizeof(loc) - 1) != 0)
                        kprintf("boot: /etc/environment write failed\n");
                if (ramfs_write_blob("/etc/default/locale", loc, sizeof(loc) - 1) != 0)
                        kprintf("boot: /etc/default/locale write failed\n");
                if (ramfs_write_blob("/root/.profile", rprofile, sizeof(rprofile) - 1) != 0)
                        kprintf("boot: /root/.profile write failed\n");
                if (ramfs_write_blob("/etc/profile.d/locale.sh", locsh, sizeof(locsh) - 1) != 0)
                        kprintf("boot: /etc/profile.d/locale.sh write failed\n");
        }
        /* /etc/issue: getty prints this before login prompt. \l = tty name (tty1, tty2, ...) */
        {
                static const char issue[] = OS_NAME" "OS_VERSION"-"OS_PREFIX" (\\l)\n\n";
                struct fs_file *ifile = fs_create_file("/etc/issue");
                if (!ifile) ifile = fs_open("/etc/issue");
                if (ifile) {
                        fs_write(ifile, issue, sizeof(issue) - 1, 0);
                        fs_file_free(ifile);
                }
        }
        /* Linux os-release: tools use ID_LIKE=linux; uname sysname is separately "Linux". */
        {
                static const char osrel[] =
                        "NAME=\"" OS_NAME "\"\n"
                        "PRETTY_NAME=\"" OS_NAME " " OS_VERSION "\"\n"
                        "ID=axonos\n"
                        "ID_LIKE=linux\n"
                        "VERSION=\"" OS_VERSION "\"\n"
                        "VERSION_ID=\"" OS_VERSION "\"\n"
                        "HOME_URL=\"https://axont.ru\"\n";
                struct fs_file *of = fs_create_file("/etc/os-release");
                if (!of) of = fs_open("/etc/os-release");
                if (of) {
                        (void)vfs_ftruncate(of, 0);
                        fs_write(of, osrel, sizeof(osrel) - 1, 0);
                        fs_file_free(of);
                }
        }
        /* /etc/securetty: TTY devices from which root can log in */
        {
                static const char securetty[] = "console\ntty1\ntty2\ntty3\ntty4\ntty5\ntty6\ntty7\ntty8\ntty9\ntty10\ntty11\ntty12\nttyS0\nttyS1\n";
                struct fs_file *sf = fs_create_file("/etc/securetty");
                if (!sf) sf = fs_open("/etc/securetty");
                if (sf) {
                        fs_write(sf, securetty, sizeof(securetty) - 1, 0);
                        fs_file_free(sf);
                }
        }
        /* /etc/motd: message of the day, shown after successful login */
        {
                static const char motd[] = "\nWelcome to " OS_NAME " " OS_VERSION "-" OS_PREFIX "\n"
                                                                   "The programs included with the AxonOS system are free software;\n"
                                                                   "the exact distribution terms for each program are described in the web.\n"
                                                                   "\n"
                                                                   "AxonOS is distributed under the MIT License.\n"
                                                                   "AxonOS comes with ABSOLUTELY NO WARRANTY, to the extent\n"
                                                                   "permitted by applicable law.\n"
                                                                   "\n"
                                                                   "Unauthorized access is prohibited. All activities are logged.\n\n";
                struct fs_file *mf = fs_create_file("/etc/motd");
                if (!mf) mf = fs_open("/etc/motd");
                if (mf) {
                        fs_write(mf, motd, sizeof(motd) - 1, 0);
                        fs_file_free(mf);
                }
        }
        /* BusyBox udhcpc default script (Linux semantics: userspace DHCP). */
        {
                (void)ramfs_mkdir("/usr");
                (void)ramfs_mkdir("/usr/share");
                (void)ramfs_mkdir("/usr/share/udhcpc");
                static const char udhcpc_script[] =
                        "#!/bin/sh\n"
                        "[ -z \"$1\" ] && exit 1\n"
                        "RESOLV_CONF=\"/etc/resolv.conf\"\n"
                        "[ -n \"$broadcast\" ] && BROADCAST=\"broadcast $broadcast\"\n"
                        "[ -n \"$subnet\" ] && NETMASK=\"netmask $subnet\"\n"
                        "case \"$1\" in\n"
                        "deconfig)\n"
                        "\tifconfig \"$interface\" 0.0.0.0\n"
                        "\t;;\n"
                        "renew|bound)\n"
                        "\tifconfig \"$interface\" \"$ip\" $BROADCAST $NETMASK\n"
                        "\tif [ -n \"$router\" ]; then\n"
                        "\t\twhile route del default gw 0.0.0.0 dev \"$interface\" 2>/dev/null; do :; done\n"
                        "\t\tfor i in $router; do\n"
                        "\t\t\troute add default gw \"$i\" dev \"$interface\"\n"
                        "\t\tdone\n"
                        "\tfi\n"
                        "\tif [ -n \"$dns\" ]; then\n"
                        "\t\techo -n > \"$RESOLV_CONF\"\n"
                        "\t\techo \"options timeout:2 attempts:5 single-request-reopen\" >> \"$RESOLV_CONF\"\n"
                        "\t\t[ -n \"$domain\" ] && echo \"search $domain\" >> \"$RESOLV_CONF\"\n"
                        "\t\tfor i in $dns; do\n"
                        "\t\t\techo \"nameserver $i\" >> \"$RESOLV_CONF\"\n"
                        "\t\tdone\n"
                        "\tfi\n"
                        "\t;;\n"
                        "esac\n"
                        "exit 0\n";
                (void)boot_seed_file_if_missing("/usr/share/udhcpc/default.script",
                    udhcpc_script, sizeof(udhcpc_script) - 1, 0755);
        }
        /* No /etc/termcap stub: ncurses uses terminfo from initfs (…/terminfo/l/linux). */

        /* OpenRC init scripts use #!/sbin/openrc-run; some initfs builds only ship
         * /usr/sbin/openrc-run. */
        {
                struct stat st;
                if (vfs_stat("/sbin/openrc-run", &st) != 0 && vfs_stat("/usr/sbin/openrc-run", &st) == 0) {
                        (void)ramfs_mkdir("/sbin");
                        if (ramfs_symlink("/sbin/openrc-run", "/usr/sbin/openrc-run") != 0) {
                                klogprintf("boot: warning: failed to link /sbin/openrc-run\n");
                        }
                }
                /* Same for openrc / openrc-init when only usr/sbin is populated. */
                if (vfs_stat("/sbin/openrc", &st) != 0 && vfs_stat("/usr/sbin/openrc", &st) == 0) {
                        (void)ramfs_mkdir("/sbin");
                        (void)ramfs_symlink("/sbin/openrc", "/usr/sbin/openrc");
                }
                if (vfs_stat("/sbin/openrc-init", &st) != 0 && vfs_stat("/usr/sbin/openrc-init", &st) == 0) {
                        (void)ramfs_mkdir("/sbin");
                        (void)ramfs_symlink("/sbin/openrc-init", "/usr/sbin/openrc-init");
                }
                if (vfs_stat("/sbin/init", &st) != 0) {
                        if (vfs_stat("/sbin/openrc-init", &st) == 0)
                                (void)ramfs_symlink("/sbin/init", "/sbin/openrc-init");
                        else if (vfs_stat("/usr/sbin/openrc-init", &st) == 0)
                                (void)ramfs_symlink("/sbin/init", "/usr/sbin/openrc-init");
                }
        }

        /* Compatibility: many distros' adduser scripts call /sbin/addgroup explicitly,
         * while initfs may only provide /usr/sbin/addgroup. Create a tiny wrapper if needed. */
        {
                struct stat st;
                if (vfs_stat("/sbin/addgroup", &st) != 0 && vfs_stat("/usr/sbin/addgroup", &st) == 0) {
                        (void)ramfs_mkdir("/sbin");
                        /* Shebang runs with argv [interp, script_path, orig_argv[1], ...]; shift drops script path so $@ = real args for addgroup */
                        static const char addgroup_wrapper[] = "#!/bin/sh\nshift\nexec /usr/sbin/addgroup \"$@\"\n";
                        const size_t L = sizeof(addgroup_wrapper) - 1;
                        struct fs_file *af = fs_create_file("/sbin/addgroup");
                        if (!af) af = fs_open("/sbin/addgroup");
                        if (af) {
                                fs_write(af, addgroup_wrapper, L, 0);
                                fs_file_free(af);
                        }
                }
        }
        boot_logo_dismiss();

        /* OpenRC rc_sys() reads /proc before init.sh mounts it; provide proc early.
         * Same for sysfs: openrc's sysfs service greps /proc/filesystems and mounts
         * /sys — pre-mount so mountinfo sees it and remount is a no-op.
         * /run tmpfs is pre-mounted earlier (with /etc/fstab) so mountinfo -q /run
         * succeeds — same as a Linux initramfs leaving /run mounted. */
        {
                (void)procfs_register();
                (void)ramfs_mkdir("/proc");
                if (procfs_mount("/proc") != 0)
                        klogprintf("boot: warning: failed to mount /proc\n");
        }
        {
                (void)sysfs_register();
                (void)ramfs_mkdir("/sys");
                if (sysfs_mount("/sys") == 0)
                        kernel_sysfs_populate_default();
                else
                        klogprintf("boot: warning: failed to mount /sys\n");
        }
        /* systemd needs a unified hierarchy before PID 1 starts. */
        if (cgroupfs_register() == 0 && cgroupfs_mount("/sys/fs/cgroup") != 0)
                klogprintf("boot: warning: failed to mount cgroup2\n");

        /* Final printk snapshot for /var/log/kernel (ring stays authoritative via /dev/kmsg). */
        klog_sync_varlog();
        boot_load_console_font();

        if (boot_mount_requested_root() != 0) {
                kprintf("boot: fatal: requested root %s unavailable; refusing live fallback\n",
                        axon_root_dev[0] ? axon_root_dev : "(invalid)");
                klogprintf("boot: fatal: requested root %s unavailable; refusing live fallback\n",
                           axon_root_dev[0] ? axon_root_dev : "(invalid)");
                for (;;) asm volatile("cli; hlt" ::: "memory");
        }

        // Prefer OpenRC (openrc-init) over BusyBox linuxrc; shell is last resort.
        if (boot_try_run_init() != 0) {
                klogprintf("fatal: There is nothing to run. Download the correct initfs from https://apm.axont.ru/Packages/initfs.cpio and place it in the root of the boot device.");
        }
        
        for(;;) {
                asm volatile("sti; hlt" ::: "memory");
        }
}
