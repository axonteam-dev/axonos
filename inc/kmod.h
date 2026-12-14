#pragma once

#include <stddef.h>
#include <stdint.h>
#include <fs.h>

#define KMOD_MAX_IMAGE_SIZE (16u * 1024u * 1024u)
#define KMOD_MAX_SECTIONS   4096u
#define KMOD_MAX_SYMBOLS    65536u
#define KMOD_NAME_LEN      56u

/* Linux x86-64 syscall numbers and capability used by the module API. */
#define KMOD_SYS_INIT_MODULE   175
#define KMOD_SYS_DELETE_MODULE 176
#define KMOD_SYS_FINIT_MODULE  313

int kmod_init(void);

/* Load modules listed in /etc/modules during early boot (paths or bare names
 * resolved under /lib/modules/<name>.ko). */
void kmod_boot_load(void);

/* Load a Linux 6.6 ET_REL module image.  Returns 0 or a negative errno. */
int kmod_load(const void *image, size_t len, const char *name, const char *args);

/* Load from an already-open VFS file; the basename is used as the module name. */
int kmod_load_file(struct fs_file *file, const char *args);

/* Unloading remains disabled until module references can be tracked safely. */
int kmod_unload(const char *name, unsigned int flags);

/* Linux /proc/modules compatible listing. */
size_t kmod_show_modules(char *buf, size_t size);

/* Linux printk-compatible symbol used by genuine .ko files. */
void printk(const char *fmt, ...);
void _printk(const char *fmt, ...);
