#include <devfs.h>
#include <serial.h>
#include <heap.h>
#include <fs.h>
#include <ramfs.h>
#include <vga.h>
#include <vbe.h>
#include <console.h>
#include <keyboard.h>
#include <thread.h>
#include <process.h>
#include <smp.h>
#include <string.h>
#include <stddef.h>
#include <spinlock.h>
#include <ext2.h>
#include <keyboard.h>
#include <disk.h>
#include <stat.h>
#include <usb.h>
#include <fbdev.h>
#include <input_evdev.h>
#include <cirrusfb.h>
#include <mouse.h>
#include <klog.h>
#include <pty.h>
#include <video.h>
#include <font.h>
#include <vt.h>

static char devfs_autofs_control_marker;

int devfs_is_autofs_control(const struct fs_file *file) {
    return file && file->driver_private == &devfs_autofs_control_marker;
}

/* Linux x86 termbits (same as fs/virt/pty.c). */
#define TTY_IGNCR   0x00000080u
#define TTY_INLCR   0x00000040u
#define TTY_ICRNL   0x00000100u
#define TTY_IXON    0x00000400u
#define TTY_OPOST   0x00000001u
#define TTY_ONLCR   0x00000004u
#define TTY_ISIG    0x00000001u
#define TTY_ICANON  0x00000002u
#define TTY_ECHO    0x00000008u
#define TTY_IFLAG_SANE (TTY_ICRNL | TTY_IXON)
#define TTY_OFLAG_SANE (TTY_OPOST | TTY_ONLCR)
#define TTY_CFLAG_SANE 0x00000CB7u /* CS8|CREAD|CLOCAL */
#define TTY_LFLAG_SANE (TTY_ISIG | TTY_ICANON | TTY_ECHO)

/* Fallback wait (ms) when the tty waiters[] table is full.  An unregistered
 * reader must never sleep unbounded (the keyboard ISR wakes only listed tids);
 * this bounds the retry so the read loop re-checks the buffer and re-arms
 * until a waiter slot opens (Linux add_wait_queue never fails this way). */
#define TTY_WAIT_FULL_FALLBACK_MS 100u

static struct devfs_tty dev_ttys[DEVFS_TTY_COUNT];
static int devfs_active = 0;
static int devfs_ready = 0;
static volatile int devfs_tty_switch_debug_active;

static struct fs_driver devfs_driver;
static struct fs_driver_ops devfs_ops;
static void *devfs_driver_data = NULL;

/* forward declarations (used by devfs_unlink) */
static int devfs_open(const char *path, struct fs_file **out_file);
static void devfs_release(struct fs_file *file);
static int devfs_tty_try_erase(struct devfs_tty *t, int tty);
static int devfs_path_to_tty(const char *path);

/* devfs is a virtual filesystem: device nodes are not removable from userspace.
   However we must implement unlink() so tools like BusyBox rm report EPERM
   instead of ENOENT (which happens when VFS falls through to other drivers). */
static int devfs_unlink(const char *path) {
    if (!path) return -3; /* ENOENT */
    /* If this path is a valid devfs node, deny removal (EPERM). */
    struct fs_file *f = NULL;
    if (devfs_open(path, &f) == 0 && f) {
        devfs_release(f);
        return -1; /* EPERM */
    }
    return -3; /* ENOENT */
}

static int devfs_chmod(const char *path, mode_t mode) {
    if (!path) return -1;
    int tty = devfs_path_to_tty(path);
    if (tty >= 0 && tty < DEVFS_TTY_COUNT) {
        thread_t *caller = thread_get_current_user();
        if (caller && caller->euid != 0 && caller->euid != dev_ttys[tty].node_uid)
            return -1;
        dev_ttys[tty].node_mode = mode & 07777u;
        return 0;
    }
    struct fs_file *f = NULL;
    if (devfs_open(path, &f) == 0 && f) {
        devfs_release(f);
        return 0;
    }
    return -1;
}

int devfs_chown(const char *path, uid_t uid, gid_t gid) {
    int tty = devfs_path_to_tty(path);
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return -1;
    thread_t *caller = thread_get_current_user();
    if (path && strcmp(path, "/dev/console") == 0) {
        static unsigned console_chown_log_budget = 12;
        if (console_chown_log_budget) {
            console_chown_log_budget--;
            klogprintf_logonly("devfs-console-chown: pid=%llu euid=%u old=%u:%u new=%u:%u\n",
                (unsigned long long)(caller ? process_pid(caller) : 0),
                (unsigned)(caller ? caller->euid : 0),
                (unsigned)dev_ttys[tty].node_uid, (unsigned)dev_ttys[tty].node_gid,
                (unsigned)uid, (unsigned)gid);
        }
    }
    if (caller && caller->euid != 0) return -1;
    if (uid != (uid_t)-1) dev_ttys[tty].node_uid = uid;
    if (gid != (gid_t)-1) dev_ttys[tty].node_gid = gid;
    return 0;
}

static inline uint32_t devfs_tty_cols(void) {
    int c = console_max_cols();
    if (c <= 0) c = MAX_COLS;
    /* vmwgfx/VBE can report a very large character grid; uncapped cols*rows*2
     * makes devfs_register() kmalloc and clear loop effectively hang boot. */
    if (c > 512) c = 512;
    return (uint32_t)c;
}

static inline uint32_t devfs_tty_rows(void) {
    int r = console_max_rows();
    if (r <= 0) r = MAX_ROWS;
    if (r > 512) r = 512;
    return (uint32_t)r;
}

static inline size_t devfs_tty_screen_bytes(void) {
    return (size_t)devfs_tty_rows() * (size_t)devfs_tty_cols() * 4u;
}

/* Console backing cell layout: 4 bytes per cell — glyph16LE + attr + pad. */
static inline uint16_t tty_cell_glyph(const uint8_t *screen, uint32_t i) {
    return (uint16_t)screen[(size_t)i * 4u] | ((uint16_t)screen[(size_t)i * 4u + 1u] << 8);
}

static inline void tty_cell_store(uint8_t *screen, uint32_t i, uint16_t glyph, uint8_t attr) {
    screen[(size_t)i * 4u] = (uint8_t)(glyph & 0xFFu);
    screen[(size_t)i * 4u + 1u] = (uint8_t)(glyph >> 8);
    screen[(size_t)i * 4u + 2u] = attr;
    screen[(size_t)i * 4u + 3u] = 0;
}

static void devfs_tty_snapshot_visible(struct devfs_tty *tty) {
    if (!tty || !tty->screen) return;
    size_t scr_sz = devfs_tty_screen_bytes();
    if (cirrusfb_is_ready()) {
        devfs_tty_switch_debug_mark("VT snapshot: cirrus begin");
        cirrusfb_snapshot_screen(tty->screen, scr_sz);
        devfs_tty_switch_debug_mark("VT snapshot: cirrus copied");
        cirrusfb_get_cursor(&tty->cursor_x, &tty->cursor_y);
        devfs_tty_switch_debug_mark("VT snapshot: cirrus cursor done");
        return;
    }
    if (vbe_is_available()) {
        devfs_tty_switch_debug_mark("VT snapshot: vbe begin");
        vbefb_snapshot_screen(tty->screen, scr_sz);
        devfs_tty_switch_debug_mark("VT snapshot: vbe copied");
        vbefb_get_cursor(&tty->cursor_x, &tty->cursor_y);
        devfs_tty_switch_debug_mark("VT snapshot: vbe cursor done");
        return;
    }
    devfs_tty_switch_debug_mark("VT snapshot: vga begin");
    const uint32_t vga_rows = devfs_tty_rows();
    uint32_t n = vga_rows * (uint32_t)MAX_COLS;
    if (n > (uint32_t)MAX_ROWS * (uint32_t)MAX_COLS)
        n = (uint32_t)MAX_ROWS * (uint32_t)MAX_COLS;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *w = (const uint8_t *)VIDEO_ADDRESS + (size_t)i * 2u;
        tty_cell_store(tty->screen, i, (uint16_t)w[0], w[1]);
    }
    uint16_t pos = get_cursor();
    devfs_tty_switch_debug_mark("VT snapshot: vga cursor done");
    uint32_t tty_cols = MAX_COLS;
    tty->cursor_x = (pos % (tty_cols * 2)) / 2;
    tty->cursor_y = pos / (tty_cols * 2);
}

/* Full-screen VGA text pack (legacy: 8-bit glyph, no second font page). */
static void tty_cells_pack_vga(const uint8_t *screen, uint32_t rows, uint32_t cols,
                               uint8_t *packed) {
    for (uint32_t y = 0; y < rows && y < (uint32_t)MAX_ROWS; y++) {
        for (uint32_t x = 0; x < cols && x < (uint32_t)MAX_COLS; x++) {
            uint32_t i = y * cols + x;
            size_t off = ((size_t)y * (uint32_t)MAX_COLS + x) * 2u;
            packed[off] = (uint8_t)(tty_cell_glyph(screen, i) & 0xFFu);
            packed[off + 1] = screen[(size_t)i * 4u + 2u];
        }
    }
}

/* Push tty backing store to the visible console (active VC only). */
static void devfs_tty_blit_to_console(struct devfs_tty *tty) {
    if (!tty || !tty->screen || video_kd_graphics()) return;
    if (cirrusfb_is_ready()) {
        cirrusfb_restore_screen(tty->screen, cirrusfb_cols(), cirrusfb_rows());
        cirrusfb_set_cursor(tty->cursor_x, tty->cursor_y);
        return;
    }
    if (vbe_is_available()) {
        vbefb_restore_screen(tty->screen, devfs_tty_cols(), devfs_tty_rows());
        vbefb_set_cursor(tty->cursor_x, tty->cursor_y);
        return;
    }
    static uint8_t packed[MAX_ROWS * MAX_COLS * 2];
    uint32_t rows = devfs_tty_rows();
    uint32_t cols = devfs_tty_cols();
    tty_cells_pack_vga(tty->screen, rows, cols, packed);
    const size_t vga_scr_sz = (size_t)MAX_COLS * (size_t)MAX_ROWS * 2u;
    size_t rows_n = rows < (uint32_t)MAX_ROWS ? rows : (uint32_t)MAX_ROWS;
    size_t cols_n = cols < (uint32_t)MAX_COLS ? cols : (uint32_t)MAX_COLS;
    size_t copy_sz = rows_n * cols_n * 2u;
    if (copy_sz > vga_scr_sz) copy_sz = vga_scr_sz;
    memcpy((uint8_t *)VIDEO_ADDRESS, packed, copy_sz);
    console_set_cursor(tty->cursor_x, tty->cursor_y);
}

/* Force the active tty's backing store back onto the visible console. */
void devfs_tty_force_reblit(int tty_idx) {
    if (tty_idx < 0 || tty_idx >= DEVFS_TTY_COUNT) return;
    if (tty_idx != devfs_get_active()) return;
    devfs_tty_blit_to_console(&dev_ttys[tty_idx]);
}

void devfs_tty_restore_sane(int tty_idx) {
    if (tty_idx < 0 || tty_idx >= DEVFS_TTY_COUNT) return;
    struct devfs_tty *t = &dev_ttys[tty_idx];
    t->term_iflag = TTY_IFLAG_SANE;
    t->term_oflag = TTY_OFLAG_SANE;
    t->term_cflag = TTY_CFLAG_SANE;
    t->term_lflag = TTY_LFLAG_SANE;
    t->term_vmin = 1;
    t->term_vtime = 0;
    t->echo_escape_state = 0;
}

/* Linux n_tty: IGNCR / ICRNL / INLCR on the byte as it arrives, ICANON or not.
 * Cooked mode (ICANON) always maps CR→NL even if userspace cleared ICRNL:
 * a TCSETS that updates iflag but leaves ICANON turned Enter into a literal
 * ^M and bash ran $'\r'. Raw/cbreak (ICANON off) still sees CR when ICRNL
 * is off — that is what readline wants. */
static int tty_map_iflag(struct devfs_tty *t, unsigned char *c) {
    uint32_t iflag = t ? t->term_iflag : TTY_IFLAG_SANE;
    int icanon = t && (t->term_lflag & TTY_ICANON);
    unsigned char ch = *c;
    if ((iflag & TTY_IGNCR) && ch == '\r')
        return 0;
    if (ch == '\r' && ((iflag & TTY_ICRNL) || icanon))
        ch = '\n';
    else if ((iflag & TTY_INLCR) && ch == '\n')
        ch = '\r';
    *c = ch;
    return 1;
}

/* Skip kernel echo of CSI/SS3. Never swallow letters: CSI final 0x70 is 'p'
 * and a leftover ESC-[ state used to hide the next typed p. */
static int tty_echo_skip_esc(struct devfs_tty *t, unsigned char uc) {
    if (!t)
        return 0;
    if ((uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') ||
        (uc >= '0' && uc <= '9')) {
        t->echo_escape_state = 0;
        return 0;
    }
    if (t->echo_escape_state == 0) {
        if (uc == 0x1Bu) {
            t->echo_escape_state = 1;
            return 1;
        }
        return 0;
    }
    if (t->echo_escape_state == 1) {
        if (uc == '[' || uc == 'O') {
            t->echo_escape_state = 2;
            return 1;
        }
        t->echo_escape_state = 0;
        return 0;
    }
    if (uc >= 0x40u && uc <= 0x7Eu)
        t->echo_escape_state = 0;
    return 1;
}

static void devfs_tty_echo_bytes(struct devfs_tty *tty, const uint8_t *bytes,
                                 size_t count);

static void tty_echo_input_byte(struct devfs_tty *t, unsigned char uc) {
    if (!t || !(t->term_lflag & TTY_ECHO) || t->id != devfs_get_active())
        return;
    if (tty_echo_skip_esc(t, uc))
        return;
    /* ICRNL folded Enter to LF; echo it as CRLF so the console cursor returns
     * to column 0 on the next line.  LF alone now preserves the column. */
    if (uc == '\n') {
        unsigned char cr = '\r';
        devfs_tty_echo_bytes(t, &cr, 1);
    }
    if (uc == '\n' || uc == '\t' || uc >= 32u)
        devfs_tty_echo_bytes(t, &uc, 1);
}

static int tty_irq_ovf_push(struct devfs_tty *t, unsigned char c) {
    unsigned long flags = 0;
    acquire_irqsave(&t->irq_ovf_lock, &flags);
    int ok = 0;
    if (t->irq_ovf_count < DEVFS_TTY_IRQ_OVF) {
        t->irq_ovf[t->irq_ovf_tail] = (char)c;
        t->irq_ovf_tail = (uint16_t)((t->irq_ovf_tail + 1u) % (unsigned)DEVFS_TTY_IRQ_OVF);
        t->irq_ovf_count++;
        ok = 1;
    }
    release_irqrestore(&t->irq_ovf_lock, flags);
    return ok;
}

static void tty_irq_ovf_flush(struct devfs_tty *t) {
    unsigned long flags = 0;
    acquire_irqsave(&t->irq_ovf_lock, &flags);
    t->irq_ovf_head = 0;
    t->irq_ovf_tail = 0;
    t->irq_ovf_count = 0;
    release_irqrestore(&t->irq_ovf_lock, flags);
}

static void tty_drain_irq_ovf_locked(struct devfs_tty *t) {
    unsigned long flags = 0;
    acquire_irqsave(&t->irq_ovf_lock, &flags);
    while (t->irq_ovf_count > 0 && t->in_count < (int)sizeof(t->inbuf)) {
        unsigned char c = (unsigned char)t->irq_ovf[t->irq_ovf_head];
        t->irq_ovf_head = (uint16_t)((t->irq_ovf_head + 1u) % (unsigned)DEVFS_TTY_IRQ_OVF);
        t->irq_ovf_count--;
        t->inbuf[t->in_tail] = (char)c;
        t->in_tail = (t->in_tail + 1) % (int)sizeof(t->inbuf);
        t->in_count++;
    }
    release_irqrestore(&t->irq_ovf_lock, flags);
}

static int tty_enqueue_byte_locked(struct devfs_tty *t, unsigned char c) {
    if ((t->term_lflag & TTY_ICANON) && (c == '\b' || c == 0x7Fu))
        return devfs_tty_try_erase(t, t->id);
    if (t->in_count < (int)sizeof(t->inbuf)) {
        t->inbuf[t->in_tail] = (char)c;
        t->in_tail = (t->in_tail + 1) % (int)sizeof(t->inbuf);
        t->in_count++;
        g_diag_pushed++;
        return 1;
    }
    if (tty_irq_ovf_push(t, c)) {
        g_diag_pushed++;
        return 0;
    }
    g_diag_dropped++;
    return 0;
}

static void tty_wake_waiters_locked(struct devfs_tty *t) {
    for (int i = 0; i < t->waiters_count; i++) {
        int tid = t->waiters[i];
        if (tid >= 0) thread_unblock(tid);
    }
    t->waiters_count = 0;
}

static void tty_wake_waiters_unlocked(struct devfs_tty *t) {
    for (int i = 0; i < t->waiters_count; i++) {
        int tid = t->waiters[i];
        if (tid >= 0) thread_unblock(tid);
    }
    t->waiters_count = 0;
}

/* Caller holds in_lock. */
static int tty_take_inbyte_locked(struct devfs_tty *t) {
    tty_drain_irq_ovf_locked(t);
    if (t->unget_char >= 0) {
        int c = t->unget_char;
        t->unget_char = -1;
        return c;
    }
    if (t->in_count <= 0)
        return -1;
    unsigned char c = (unsigned char)t->inbuf[t->in_head];
    t->in_head = (t->in_head + 1) % (int)sizeof(t->inbuf);
    t->in_count--;
    return (int)c;
}

static int tty_pending_locked(struct devfs_tty *t) {
    int v;
    unsigned long flags = 0;
    tty_drain_irq_ovf_locked(t);
    v = t->in_count;
    if (t->unget_char >= 0)
        v++;
    acquire_irqsave(&t->irq_ovf_lock, &flags);
    v += t->irq_ovf_count;
    release_irqrestore(&t->irq_ovf_lock, flags);
    return v;
}

/* Caller must hold tty->out_lock (locked variant, see wrapper below). */
static int devfs_tty_leave_alt_screen_locked(struct devfs_tty *tty) {
    if (!tty->alt_active) return 0;
    size_t scr_sz = devfs_tty_screen_bytes();
    if (tty->alt_screen && tty->screen)
        memcpy(tty->screen, tty->alt_screen, scr_sz);
    if (tty->alt_screen) {
        kfree(tty->alt_screen);
        tty->alt_screen = NULL;
    }
    tty->alt_active = 0;
    tty->cursor_x = tty->saved_x;
    tty->cursor_y = tty->saved_y;
    tty->acs_mode = 0;
    tty->g0_is_acs = 0;
    tty->insert_mode = 0;
    tty->need_wrap = 0;
    tty->ansi_escape_state = 0;
    if (tty->id == devfs_get_active())
        devfs_tty_blit_to_console(tty);
    return 1;
}

int devfs_tty_leave_alt_screen(int tty_idx) {
    if (tty_idx < 0 || tty_idx >= DEVFS_TTY_COUNT) return 0;
    struct devfs_tty *tty = &dev_ttys[tty_idx];
    unsigned long flags;
    acquire_irqsave(&tty->out_lock, &flags);
    int r = devfs_tty_leave_alt_screen_locked(tty);
    release_irqrestore(&tty->out_lock, flags);
    return r;
}

/* Fast clear for tty backing buffer. */
static inline void devfs_tty_clear_backing_fast(struct devfs_tty *tty, uint8_t attr) {
    if (!tty || !tty->screen) return;
    uint32_t cells = devfs_tty_rows() * devfs_tty_cols();
    for (uint32_t i = 0; i < cells; i++)
        tty_cell_store(tty->screen, i, (uint16_t)' ', attr);
}

static void devfs_tty_init_scroll(struct devfs_tty *tty) {
    uint32_t rows = devfs_tty_rows();
    if (rows == 0) rows = 1;
    tty->scroll_top = 0;
    tty->scroll_bottom = rows - 1;
}

static void devfs_tty_scroll_backing(struct devfs_tty *tty, uint32_t top, uint32_t bottom) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0 || top >= bottom)
        return;
    if (bottom >= rows) bottom = rows - 1;
    size_t row_bytes = (size_t)cols * 4u;
    memmove(tty->screen + (size_t)top * row_bytes,
            tty->screen + (size_t)(top + 1u) * row_bytes,
            (size_t)(bottom - top) * row_bytes);
    for (uint32_t x = 0; x < cols; x++)
        tty_cell_store(tty->screen, bottom * cols + x, (uint16_t)' ', tty->current_attr);
}

static void devfs_tty_scroll_backing_down(struct devfs_tty *tty, uint32_t top,
                                          uint32_t bottom) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0 || top >= bottom)
        return;
    if (bottom >= rows)
        bottom = rows - 1;

    size_t row_bytes = (size_t)cols * 4;
    for (uint32_t y = bottom; y > top; y--) {
        memcpy(tty->screen + (size_t)y * row_bytes,
               tty->screen + (size_t)(y - 1) * row_bytes, row_bytes);
    }
    for (uint32_t x = 0; x < cols; x++)
        tty_cell_store(tty->screen, top * cols + x, (uint16_t)' ', tty->current_attr);
}

static void devfs_tty_scroll_region_up(struct devfs_tty *tty, int tty_on_vga) {
    uint32_t top = tty->scroll_top;
    uint32_t bot = tty->scroll_bottom;
    devfs_tty_scroll_backing(tty, top, bot);
    if (tty_on_vga) {
        /*
         * Reading legacy VGA VRAM is extremely slow on virtual hardware.
         * The backing buffer already contains the scrolled result, so publish
         * it using wide write-only stores instead of VRAM read-modify-copy.
         */
        if (!cirrusfb_is_ready() && !vbe_is_available()) {
            static uint8_t packed[MAX_ROWS * MAX_COLS * 2];
            uint32_t rows = devfs_tty_rows();
            uint32_t cols = devfs_tty_cols();
            tty_cells_pack_vga(tty->screen, rows, cols, packed);
            vga_blit_cells(packed, top, bot);
        } else {
            console_scroll_region_up(top, bot, tty->current_attr);
        }
    }
}

static void devfs_tty_newline(struct devfs_tty *tty, int tty_on_vga) {
    uint32_t rows = devfs_tty_rows();
    if (rows == 0) return;
    uint32_t bot = tty->scroll_bottom;
    if (bot >= rows) bot = rows - 1;
    if (tty->cursor_y == bot) {
        devfs_tty_scroll_region_up(tty, tty_on_vga);
        tty->cursor_y = bot;
    } else if (tty->cursor_y + 1 < rows) {
        tty->cursor_y++;
    }
    /* LF advances the row but preserves the column (VT100/xterm).  The column
     * is only reset by an explicit CR; tmux repaints panes with bare LF and
     * relies on the column (e.g. 82) surviving so its per-column erase stays
     * inside the pane instead of wiping the screen from column 0. */
    tty->need_wrap = 0;
    if (tty_on_vga)
        console_set_cursor(tty->cursor_x, tty->cursor_y);
}

static void devfs_tty_store_xy(struct devfs_tty *tty, uint32_t x, uint32_t y, uint16_t ch) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0)
        return;
    if (y >= rows) y = rows - 1;
    if (x >= cols) x = cols - 1;
    tty_cell_store(tty->screen, y * cols + x, ch, tty->current_attr);
}

static void devfs_tty_store_at_cursor(struct devfs_tty *tty, uint16_t ch) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0)
        return;
    if (tty->cursor_y >= rows) tty->cursor_y = rows - 1;
    if (tty->cursor_x >= cols) tty->cursor_x = cols - 1;
    tty_cell_store(tty->screen, tty->cursor_y * cols + tty->cursor_x, ch, tty->current_attr);
}

static void devfs_tty_advance_cursor(struct devfs_tty *tty) {
    uint32_t cols = devfs_tty_cols();
    if (cols == 0)
        return;
    if (tty->cursor_x + 1 >= cols) {
        tty->cursor_x = cols - 1;
        tty->need_wrap = 1;
    } else {
        tty->cursor_x++;
        tty->need_wrap = 0;
    }
}

/* Erase tty backing from (from_x, y) through end of line (for non-visible VC). */
static void devfs_tty_buf_erase_eol(struct devfs_tty *tty, uint32_t from_x, uint32_t y, uint8_t attr) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0 || y >= rows || from_x >= cols) return;
    for (uint32_t rx = from_x; rx < cols; rx++) {
        tty_cell_store(tty->screen, y * cols + rx, (uint16_t)' ', attr);
    }
}

/* Push backing-store cells [x0..x1] on row y to the visible console. */
static void devfs_tty_blit_cells(struct devfs_tty *tty, uint32_t x0, uint32_t x1, uint32_t y) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0 || y >= rows)
        return;
    /* Linux KD_GRAPHICS: userspace owns the framebuffer (Xorg). */
    if (video_kd_graphics())
        return;
    if (x0 >= cols)
        return;
    if (x1 >= cols)
        x1 = cols - 1;
    if (x0 > x1)
        return;
    for (uint32_t x = x0; x <= x1; x++) {
        uint16_t ch = tty_cell_glyph(tty->screen, y * cols + x);
        uint8_t attr = tty->screen[((size_t)y * cols + x) * 4u + 2u];
        if (cirrusfb_is_ready())
            cirrusfb_putch_xy(x, y, ch, attr);
        else
            console_putch_xy(x, y, ch, attr);
    }
}

/* Insert blank cells at (x0,y), shifting [x0..cols) right. Cursor stays put. */
static void devfs_tty_insert_cells(struct devfs_tty *tty, int tty_on_vga, uint32_t x0, uint32_t y,
                                   int n) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0 || y >= rows || n <= 0)
        return;
    if (x0 >= cols)
        return;
    if ((uint32_t)n > cols - x0)
        n = (int)(cols - x0);
    for (int k = 0; k < n; k++) {
        for (uint32_t x = cols - 1; x > x0; x--) {
            size_t base = ((size_t)y * cols) * 4u;
            memcpy(tty->screen + base + (size_t)x * 4u,
                   tty->screen + base + (size_t)(x - 1) * 4u, 4u);
        }
        tty_cell_store(tty->screen, y * cols + x0, (uint16_t)' ', tty->current_attr);
    }
    if (tty_on_vga)
        devfs_tty_blit_cells(tty, x0, cols - 1, y);
}

/* Delete n cells at (x0,y), shifting left; blanks fill the end of the line. */
static void devfs_tty_delete_cells(struct devfs_tty *tty, int tty_on_vga, uint32_t x0, uint32_t y,
                                   int n) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0 || y >= rows || n <= 0)
        return;
    if (x0 >= cols)
        return;
    if ((uint32_t)n > cols - x0)
        n = (int)(cols - x0);
    for (uint32_t x = x0; x + (uint32_t)n < cols; x++) {
        size_t base = ((size_t)y * cols) * 4u;
        memcpy(tty->screen + base + (size_t)x * 4u,
               tty->screen + base + (size_t)(x + (uint32_t)n) * 4u, 4u);
    }
    for (uint32_t x = cols - (uint32_t)n; x < cols; x++) {
        tty_cell_store(tty->screen, y * cols + x, (uint16_t)' ', tty->current_attr);
    }
    if (tty_on_vga)
        devfs_tty_blit_cells(tty, x0, cols - 1, y);
}

/* Erase n cells from (x0,y) with spaces; cursor does not move (CSI X / ech). */
static void devfs_tty_erase_cells(struct devfs_tty *tty, int tty_on_vga, uint32_t x0, uint32_t y,
                                  int n) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0 || y >= rows || n <= 0)
        return;
    if (x0 >= cols)
        return;
    if ((uint32_t)n > cols - x0)
        n = (int)(cols - x0);
    uint32_t x1 = x0 + (uint32_t)n - 1u;
    for (uint32_t x = x0; x <= x1; x++) {
        tty_cell_store(tty->screen, y * cols + x, (uint16_t)' ', tty->current_attr);
    }
    if (tty_on_vga)
        console_clear_line_segment(x0, x1, y, tty->current_attr);
}

/* Minimal tty output into backing store only (no VGA), for non-active virtual consoles. */
static void devfs_tty_virtual_putc(struct devfs_tty *tty, uint8_t c) {
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    if (!tty || !tty->screen || cols == 0 || rows == 0) return;

    if (c == '\n') {
        if (tty->cursor_y + 1 < rows) tty->cursor_y++;
        return;
    }
    if (c == '\r') {
        tty->cursor_x = 0;
        return;
    }
    /* Non-destructive BS/DEL — same as Linux console (cursor left only). */
    if (c == '\b' || c == 0x7F) {
        if (tty->cursor_x > 0)
            tty->cursor_x--;
        return;
    }
    if (c == '\t') {
        uint32_t n = 8u - (tty->cursor_x % 8u);
        if (n == 0) n = 8;
        for (uint32_t k = 0; k < n; k++) {
            devfs_tty_virtual_putc(tty, ' ');
        }
        return;
    }
    if (tty->cursor_y >= rows) tty->cursor_y = rows - 1;
    if (tty->cursor_x >= cols) {
        tty->cursor_x = 0;
        if (tty->cursor_y + 1 < rows) tty->cursor_y++;
        else tty->cursor_y = rows - 1;
    }
    tty_cell_store(tty->screen, tty->cursor_y * cols + tty->cursor_x, (uint16_t)c, tty->current_attr);
    tty->cursor_x++;
    if (tty->cursor_x >= cols) {
        tty->cursor_x = 0;
        if (tty->cursor_y + 1 < rows) tty->cursor_y++;
        else tty->cursor_y = rows - 1;
    }
}

/* Active-VC putc through console abstraction.
   We sync driver cursor from tty->cursor_x/y before emitting, then pull it back,
   so the backend (VGA text vs framebuffer) can't get out of step. */
/* DEC special graphics (what ncurses uses for ACS): map G0 charset bytes to glyphs
   in our 8x16 font (indices 0x00-0x7F only). */
static uint8_t devfs_tty_acs_translate(uint8_t ch, int acs_on) {
    if (!acs_on)
        return ch;
    unsigned c = (unsigned)ch;
    if (c == 0x5fu)
        return (uint8_t)' ';
    if (c >= 0x60u && c <= 0x7eu) {
        static const uint8_t map[31] = {
            0x04, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0f, 0x0f,
            0x1b, 0x1a, 0x0e, 0x0e, 0x0e, 0x0e, 0x0e, 0x18,
            0x1a, 0x16, 0x0e, 0x16, 0x16, 0x16, 0x16, 0x16,
            0x0e, 0x1a, 0x18, 0x7b, 0x7c, 0x7d, 0x7e,
        };
        return map[c - 0x60u];
    }
    return ch;
}

static void devfs_tty_emit_byte(struct devfs_tty *tty, int tty_on_vga, uint8_t ch);
static ssize_t devfs_write(struct fs_file *file, const void *buf, size_t size, size_t offset);
static ssize_t devfs_tty_write_stream(struct devfs_tty *tty, const char *s,
                                      size_t size, const char *path);

enum devfs_vt_state {
    DEVFS_VT_GROUND = 0,
    DEVFS_VT_ESCAPE,
    DEVFS_VT_CSI,
    DEVFS_VT_SS3,
    DEVFS_VT_G1_SELECT,
    DEVFS_VT_G0_SELECT,
    DEVFS_VT_OSC,
    DEVFS_VT_OSC_ESC,
    DEVFS_VT_STRING,
    DEVFS_VT_STRING_ESC,
};

static void devfs_tty_vt_reset(struct devfs_tty *tty) {
    tty->ansi_escape_state = DEVFS_VT_GROUND;
    tty->ansi_csi_private = 0;
    tty->ansi_param_count = 0;
    tty->ansi_current_param = 0;
}

void devfs_tty_console_write_locked(struct devfs_tty *tty, const char *s, size_t n) {
    if (!tty || !s || n == 0)
        return;
    serial_console_write(s, n);

    /*
     * printk is not a userspace VT writer.  Render it without touching the
     * userspace escape state: otherwise a kernel byte can finish an ESC/CSI
     * left by an application, or leave one that consumes the next stdout byte.
     */
    uint8_t saved_acs = tty->acs_mode;
    uint8_t saved_insert = tty->insert_mode;
    /* A VT switch may have completed before we acquired this tty's lock. */
    int visible = tty->id == devfs_get_active() && !video_vt_graphics(tty->id);
    tty->acs_mode = 0;
    tty->insert_mode = 0;
    if (visible) console_begin_tty_batch();
    for (size_t i = 0; i < n; i++) {
        /* Long printk bursts mask IRQs too — keep the 8042 drained. */
        if ((i & 0x0Fu) == 0)
            keyboard_poll_drain();
        uint8_t ch = (uint8_t)s[i];
        if (ch == '\n')
            devfs_tty_emit_byte(tty, visible, '\r');
        if (ch == '\b' || ch == '\t' || ch == '\n' || ch == '\r' ||
            ch == 0x0B || ch == 0x0C ||
            (ch >= 0x20 && ch != 0x7F))
            devfs_tty_emit_byte(tty, visible, ch);
    }
    if (visible) {
        console_set_cursor(tty->cursor_x, tty->cursor_y);
        console_end_tty_batch();
    }
    tty->acs_mode = saved_acs;
    tty->insert_mode = saved_insert;
}

/*
 * Console paint re-entrancy guard.  Both kprintf (drv/video/vga.c) and
 * devfs_tty_console_write take tty->out_lock with IF=0 for the whole paint.
 * If an exception (page fault / GPF / stray font pointer) fires while a paint
 * is in progress, the fault handler's kprintf/klogprintf would re-enter that
 * spinlock on the same CPU and spin forever with IRQs disabled — a permanent
 * total freeze ("hang while printing").  Enter() returns 0 for the nested
 * call and the output is dropped instead.
 */
volatile int devfs_tty_render_depth = 0;

int devfs_tty_console_enter(void) {
    if (devfs_tty_render_depth)
        return 0;
    devfs_tty_render_depth = 1;
    return 1;
}

void devfs_tty_console_leave(void) {
    devfs_tty_render_depth = 0;
}

void devfs_tty_console_write(const char *s, size_t n) {
    if (!s || n == 0)
        return;
    struct devfs_tty *tty = devfs_get_tty_by_index(devfs_get_active());
    if (!tty)
        return;
    if (!devfs_tty_console_enter())
        return;
    unsigned long flags = 0;
    acquire_irqsave(&tty->out_lock, &flags);
    devfs_tty_console_write_locked(tty, s, n);
    release_irqrestore(&tty->out_lock, flags);
    devfs_tty_console_leave();
}

static void devfs_tty_emit_byte_impl(struct devfs_tty *tty, int tty_on_vga, uint8_t raw);
static void devfs_tty_put_glyph(struct devfs_tty *tty, int tty_on_vga, uint16_t glyph);

/*
 * UTF-8 output folding for the console.  Ground-state bytes >=0x80 are assembled
 * into codepoints; each completed codepoint is mapped to a font glyph through
 * con_unimap_lookup().  A codepoint with no glyph (or invalid UTF-8) renders '?'.
 *
 * Returns:
 *   0 -> `*out` holds a byte/glyph for the caller to render;
 *   1 -> the byte was consumed as (part of) a multi-byte sequence, nothing to render.
 *   On an invalid lead followed by a non-continuation, the broken sequence renders
 *   '?' and 0xFF is returned so the caller emits the fresh byte afterwards.
 */
static int devfs_tty_utf8_fold(struct devfs_tty *tty, uint8_t raw, uint16_t *out) {
    if (raw < 0x80) {
        if (tty->utf8_n) { /* truncation of an unfinished sequence */
            tty->utf8_n = 0;
            tty->utf8_cp = 0;
            *out = '?';
            return 0;
        }
        *out = raw;
        return 0;
    }
    if (tty->utf8_n == 0) {
        if ((raw & 0xE0) == 0xC0)   { tty->utf8_n = 1; tty->utf8_cp = raw & 0x1Fu; return 1; }
        if ((raw & 0xF0) == 0xE0)   { tty->utf8_n = 2; tty->utf8_cp = raw & 0x0Fu; return 1; }
        if ((raw & 0xF8) == 0xF0)   { tty->utf8_n = 3; tty->utf8_cp = raw & 0x07u; return 1; }
        /* Lone continuation byte or 0xFC/0xFD/0xFE/0xFF: no glyph for it. */
        *out = '?';
        return 0;
    }
    if ((raw & 0xC0) != 0x80) {
        /* Invalid continuation: the pending sequence dies, then reprocess `raw`. */
        tty->utf8_n = 0;
        tty->utf8_cp = 0;
        *out = 0xFF;
        return 0;
    }
    tty->utf8_cp = (tty->utf8_cp << 6) | (raw & 0x3Fu);
    if (--tty->utf8_n)
        return 1;
    uint32_t cp = tty->utf8_cp;
    tty->utf8_cp = 0;
    int g = con_unimap_lookup(cp);
    *out = (g >= 0 && g < FONT_GLYPH_CACHE) ? (uint16_t)g : (uint16_t)'?';
    return 0;
}

/* Store/advance a printable glyph (after UTF-8 decode + ACS). */
static void devfs_tty_put_glyph(struct devfs_tty *tty, int tty_on_vga, uint16_t glyph) {
    if (tty->need_wrap) {
        tty->cursor_x = 0;
        devfs_tty_newline(tty, tty_on_vga);
    }
    /* IRM: shift line right before writing, like Linux vt / xterm. */
    if (tty->insert_mode)
        devfs_tty_insert_cells(tty, tty_on_vga, tty->cursor_x, tty->cursor_y, 1);
    devfs_tty_store_at_cursor(tty, glyph);
    if (tty_on_vga) {
        if (cirrusfb_is_ready())
            cirrusfb_putch_xy(tty->cursor_x, tty->cursor_y, glyph, tty->current_attr);
        else
            console_putch_xy(tty->cursor_x, tty->cursor_y, glyph, tty->current_attr);
        devfs_tty_advance_cursor(tty);
        /* Keep fbcon SW cursor on the cell after the glyph (echo has no end_batch). */
        console_set_cursor(tty->cursor_x, tty->cursor_y);
    } else {
        devfs_tty_advance_cursor(tty);
    }
}

static void devfs_tty_emit_byte_impl(struct devfs_tty *tty, int tty_on_vga, uint8_t raw) {
    uint16_t ch;
    /* Fold UTF-8 first; 0xFF flags "render '?' then reprocess the same byte". */
    for (;;) {
        int r = devfs_tty_utf8_fold(tty, raw, &ch);
        if (r)
            return; /* consumed as a continuation — nothing to paint yet */
        if (ch == 0xFF) {
            devfs_tty_put_glyph(tty, tty_on_vga, '?');
            continue; /* reprocess the invalid byte as a fresh sequence */
        }
        break;
    }
    if (ch < 0x100u)
        ch = devfs_tty_acs_translate((uint8_t)ch, tty->acs_mode);
    /*
     * Linux VT C0 handling: controls act on the terminal and are never
     * rendered as glyphs.  In particular readline writes BEL when completion
     * is ambiguous; painting byte 0x07 produced the spurious first-Tab mark.
     */
    if (ch == 0x00 || ch == 0x07 || ch == 0x7F)
        return;
    if (ch == '\n' || ch == 0x0B || ch == 0x0C) {
        devfs_tty_newline(tty, tty_on_vga);
        return;
    }
    if (ch == '\r') {
        tty->cursor_x = 0;
        tty->need_wrap = 0;
        return;
    }
    /*
     * BS (0x08): Linux VT moves the cursor left and does NOT erase.
     * Shells/nano use \b to walk left when editing; erasing here wiped the
     * tail of the line as the cursor moved (looked like "left arrow clears").
     * Destructive backspace is the app's job: "\b \b" or CSI sequences.
     */
    if (ch == '\b' || ch == 0x7F) {
        if (tty->cursor_x > 0 && !tty->need_wrap)
            tty->cursor_x--;
        tty->need_wrap = 0;
        return;
    }
    if (ch == '\t') {
        uint32_t cols = devfs_tty_cols();
        if (cols == 0)
            return;
        uint32_t next = (tty->cursor_x + 8u) & ~7u;
        tty->cursor_x = next < cols ? next : cols - 1;
        if (tty_on_vga)
            console_set_cursor(tty->cursor_x, tty->cursor_y);
        return;
    }
    devfs_tty_put_glyph(tty, tty_on_vga, ch);
}

/* Entry point kept for callers; the UTF-8 decode is orthogonal to the ACS shift. */
static void devfs_tty_emit_byte(struct devfs_tty *tty, int tty_on_vga, uint8_t ch) {
    devfs_tty_emit_byte_impl(tty, tty_on_vga, ch);
}

static void devfs_tty_echo_bytes(struct devfs_tty *tty, const uint8_t *bytes,
                                 size_t count) {
    if (!tty || !bytes || count == 0 || tty->id != devfs_get_active())
        return;
    if (!try_acquire(&tty->out_lock))
        return;

    int visible = !video_kd_graphics();
    if (visible) console_begin_tty_batch();
    for (size_t i = 0; i < count; i++)
        devfs_tty_emit_byte(tty, visible, bytes[i]);
    if (visible) {
        console_set_cursor(tty->cursor_x, tty->cursor_y);
        console_end_tty_batch();
    }
    release(&tty->out_lock);
}

/* simple block device node registry for /dev/hdN */
struct devfs_block {
    char path[32];
    int device_id;
    uint32_t start_lba;
    uint32_t sectors;
    spinlock_t io_lock; /* сериализация read/write для стабильности */
};
static struct devfs_block dev_blocks[64];
static int dev_block_count = 0;

int devfs_file_block_device(const struct fs_file *file, int *device_id) {
    if (!file || file->fs_private != &devfs_driver_data || !device_id)
        return 0;
    for (int i = 0; i < dev_block_count; i++) {
        if (file->driver_private != &dev_blocks[i])
            continue;
        if (!dev_blocks[i].path[0] || dev_blocks[i].device_id < 0 ||
            !dev_blocks[i].sectors)
            return DISK_ERR_IO;
        *device_id = dev_blocks[i].device_id;
        return 1;
    }
    return 0;
}

/* character device nodes (e.g., /dev/fb0) */
struct devfs_char {
    char path[32];
    void *driver_private;
};
static struct devfs_char dev_chars[32];
static int dev_char_count = 0;
static spinlock_t dev_chars_lock;
static uint32_t devfs_rand_state = 0x12345678;
/* special device names exposed under /dev */
static const char * const devfs_special_names[] = {
    "null", "zero", "random",
    "stdin", "stdout", "stderr",
    "tty",          /* controlling tty (alias to thread-attached tty) */
    "urandom",
    "full",
    "ptmx",         /* Unix98 PTY master multiplexor (node present; pty pair TBD) */
    "kmsg",         /* Linux MEM_MAJOR 1, minor 11 — OpenRC seed_dev / udev */
};
static const int devfs_special_count = sizeof(devfs_special_names) / sizeof(devfs_special_names[0]);

/* Linux-like virtual directories under /dev. Always listed; some start empty. */
static const char * const devfs_subdir_names[] = {
    "input", "pts", "shm", "fd", "net",
};
static const int devfs_subdir_count =
    (int)(sizeof(devfs_subdir_names) / sizeof(devfs_subdir_names[0]));

/* Directory handle kinds — readdir must key off this, not path strings
 * (BusyBox opens "/dev/pts/" with a trailing slash and used to fall through
 * into the /dev root listing → ls: /dev/pts/console: No such file...). */
enum {
    DEVFS_DIR_ROOT = 1,
    DEVFS_DIR_INPUT = 2,
    DEVFS_DIR_EMPTY = 3, /* shm / fd / net stubs: only . and .. */
    DEVFS_DIR_PTS = 4,   /* /dev/pts — allocated slave names */
};
typedef struct {
    int is_dir;
    int kind;
    int dir_count;
} devfs_dir_t;

/* entropy and RNG state */
static uint32_t devfs_entropy = 0;
static int devfs_random_waiters[16];
static int devfs_random_waiters_count = 0;

/* simple ring buffers for /dev/stdout and /dev/stderr to allow reading */
typedef struct {
    char *buf;
    size_t head;
    size_t tail;
    size_t cap;
    spinlock_t lock;
    int waiters[8];
    int waiters_count;
} stdio_ring_t;
static stdio_ring_t stdio_bufs[2]; /* 0 = stdout, 1 = stderr */

/* Parse a canonical decimal VT number without accepting suffixes or overflow. */
static int devfs_vt_number(const char *s) {
    if (*s < '0' || *s > '9') return -1;
    int n = *s++ - '0';
    if (*s >= '0' && *s <= '9') {
        if (n == 0) return -1;
        n = n * 10 + (*s++ - '0');
    }
    return *s == '\0' && n <= DEVFS_TTY_COUNT ? n : -1;
}

/* helper: get tty index from path like /dev/ttyN */
static int devfs_path_to_tty(const char *path) {
    if (!path) return -1;
    if (strcmp(path, "/dev/console") == 0) return 0;
    /* /dev/N -> ttyN (getty/inittab sometimes passes "1" = tty1 = first VC) */
    if (strncmp(path, "/dev/", 5) == 0) {
        int n = devfs_vt_number(path + 5);
        if (n >= 1 && n <= DEVFS_TTY_COUNT) return n - 1;  /* 1->0, 2->1, ... */
        if (n == 0) return 0;
    }
    /* /dev/vc/N -> ttyN (BusyBox CURRENT_VC = /dev/vc/0) */
    if (strncmp(path, "/dev/vc/", 8) == 0) {
        int n = devfs_vt_number(path + 8);
        if (n >= 0) return n == 0 ? devfs_get_active() : n - 1;
    }
    if (strncmp(path, "/dev/tty", 8) == 0) {
        /* /dev/ttyS0 -> map to tty0 (serial console alias) */
        if (path[8] == 'S' && path[9] >= '0' && path[9] <= '9' && path[10] == '\0') {
            int sn = path[9] - '0';
            if (sn >= 0 && sn < DEVFS_TTY_COUNT) return sn;
            return 0;
        }
        /* /dev/ttyN: Linux tty1 = first VC, tty2 = second VC. Our index 0 = first VC. */
        {
            int n = devfs_vt_number(path + 8);
            if (n >= 1 && n <= DEVFS_TTY_COUNT) return n - 1;  /* tty1->0, tty2->1, ... */
            if (n == 0) return devfs_get_active(); /* tty0 is the foreground VT */
        }
    }
    return -1;
}

static struct fs_file *devfs_alloc_file(const char *path, int tty) {
    struct fs_file *f = (struct fs_file*)kmalloc(sizeof(struct fs_file));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    size_t plen = strlen(path) + 1;
    char *pp = (char*)kmalloc(plen);
    if (!pp) { kfree(f); return NULL; }
    memcpy(pp, path, plen);
    f->path = (const char*)pp;
    f->fs_private = &devfs_driver_data;
    f->driver_private = (void*)&dev_ttys[tty];
    f->type = FS_TYPE_REG;
    f->size = 0;
    f->pos = 0;
    f->refcount = 1;
    return f;
}

static int devfs_create(const char *path, struct fs_file **out_file) {
    (void)path; (void)out_file;
    /* devfs does not support file creation */
    return -1;
}

static int devfs_open(const char *path, struct fs_file **out_file) {
    if (!path) return -1;
    /* directory /dev */
    if (strcmp(path, "/dev") == 0 || strcmp(path, "/dev/") == 0) {
        struct fs_file *f = (struct fs_file*)kmalloc(sizeof(struct fs_file));
        if (!f) return -1;
        memset(f, 0, sizeof(*f));
        size_t plen = strlen(path) + 1;
        char *pp = (char*)kmalloc(plen);
        if (!pp) { kfree(f); return -1; }
        memcpy(pp, path, plen);
        f->path = (const char*)pp;
        devfs_dir_t *h = kmalloc(sizeof(*h));
        if (!h) { kfree((void*)f->path); kfree(f); return -1; }
        h->is_dir = 1;
        h->kind = DEVFS_DIR_ROOT;
        h->dir_count = 0;
        f->driver_private = (void*)h;
        f->type = FS_TYPE_DIR;
        f->size = 0;
        f->pos = 0;
        f->fs_private = &devfs_driver_data;
        f->refcount = 1;
        *out_file = f;
        return 0;
    }
    /* Linux-like virtual subdirs: /dev/{input,pts,shm,fd,net} */
    for (int di = 0; di < devfs_subdir_count; di++) {
        char dpath[40];
        snprintf(dpath, sizeof(dpath), "/dev/%s", devfs_subdir_names[di]);
        size_t dlen = strlen(dpath);
        if (strcmp(path, dpath) == 0 ||
            (strncmp(path, dpath, dlen) == 0 && path[dlen] == '/' && path[dlen + 1] == '\0')) {
            struct fs_file *f = (struct fs_file*)kmalloc(sizeof(struct fs_file));
            if (!f) return -1;
            memset(f, 0, sizeof(*f));
            size_t plen = strlen(dpath) + 1;
            char *pp = (char*)kmalloc(plen);
            if (!pp) { kfree(f); return -1; }
            memcpy(pp, dpath, plen);
            f->path = (const char*)pp;
            devfs_dir_t *h = kmalloc(sizeof(*h));
            if (!h) { kfree((void*)f->path); kfree(f); return -1; }
            h->is_dir = 1;
            if (strcmp(devfs_subdir_names[di], "input") == 0)
                h->kind = DEVFS_DIR_INPUT;
            else if (strcmp(devfs_subdir_names[di], "pts") == 0)
                h->kind = DEVFS_DIR_PTS;
            else
                h->kind = DEVFS_DIR_EMPTY;
            h->dir_count = (h->kind == DEVFS_DIR_INPUT) ? 1 : 0;
            f->driver_private = (void*)h;
            f->type = FS_TYPE_DIR;
            f->size = 0;
            f->pos = 0;
            f->fs_private = &devfs_driver_data;
            f->refcount = 1;
            *out_file = f;
            return 0;
        }
    }
    /* /dev/fd/N — Linux: open equals dup(N) of the calling process. */
    if (strncmp(path, "/dev/fd/", 8) == 0 && path[8] >= '0' && path[8] <= '9') {
        int n = 0;
        for (const char *p = path + 8; *p >= '0' && *p <= '9'; p++)
            n = n * 10 + (*p - '0');
        if (n < 0 || n >= THREAD_MAX_FD) return -1;
        thread_t *cur = thread_current();
        if (!cur) cur = thread_get_current_user();
        if (!cur) return -1;
        struct fs_file *src = (cur->process && n < PROCESS_MAX_FD)
            ? cur->process->fds[n] : cur->fds[n];
        if (!src) return -1;
        fs_file_get(src);
        *out_file = src;
        return 0;
    }
    /* block device? */
    int bi = devfs_find_block_by_path(path);
    if (bi >= 0) {
        struct fs_file *f = (struct fs_file*)kmalloc(sizeof(struct fs_file));
        if (!f) return -1;
        memset(f, 0, sizeof(*f));
        size_t plen = strlen(path) + 1;
        char *pp = (char*)kmalloc(plen);
        if (!pp) { kfree(f); return -1; }
        memcpy(pp, path, plen);
        f->path = (const char*)pp;
        f->fs_private = &devfs_driver_data;
        f->driver_private = (void*)&dev_blocks[bi];
        f->type = FS_TYPE_REG;
        f->size = (off_t)dev_blocks[bi].sectors * 512;
        f->pos = 0;
        f->refcount = 1;
        *out_file = f;
        return 0;
    }
    /* character device nodes (registered via devfs_create_char_node) */
    for (int ci = 0; ci < __atomic_load_n(&dev_char_count, __ATOMIC_ACQUIRE); ci++) {
        if (strcmp(path, dev_chars[ci].path) == 0) {
            struct fs_file *f = (struct fs_file*)kmalloc(sizeof(struct fs_file));
            if (!f) return -1;
            memset(f, 0, sizeof(*f));
            size_t plen = strlen(path) + 1;
            char *pp = (char*)kmalloc(plen);
            if (!pp) { kfree(f); return -1; }
            memcpy(pp, path, plen);
            f->path = (const char*)pp;
            f->fs_private = &devfs_driver_data;
            f->driver_private = __atomic_load_n(&dev_chars[ci].driver_private, __ATOMIC_ACQUIRE);
            f->type = FS_TYPE_REG;
            f->size = (strcmp(path, "/dev/fb0") == 0) ? (size_t)fbdev_byte_len() : 0;
            f->pos = 0;
            f->refcount = 1;
            *out_file = f;
            if (strcmp(path, "/dev/fb0") == 0) {
                static int fb0_open_log = 4;
                if (fb0_open_log-- > 0)
                    kprintf("fbdev: open /dev/fb0 active=%d len=%zu\n",
                            fbdev_is_active(), (size_t)f->size);
            }
            return 0;
        }
    }
    /* special device nodes like /dev/null, /dev/zero, /dev/random, /dev/stdin/out/err */
    for (int si = 0; si < devfs_special_count; si++) {
        char spath[32];
        snprintf(spath, sizeof(spath), "/dev/%s", devfs_special_names[si]);
        if (strcmp(path, spath) == 0) {
            struct fs_file *f = (struct fs_file*)kmalloc(sizeof(struct fs_file));
            if (!f) return -1;
            memset(f, 0, sizeof(*f));
            size_t plen = strlen(path) + 1;
            char *pp = (char*)kmalloc(plen);
            if (!pp) { kfree(f); return -1; }
            memcpy(pp, path, plen);
            f->path = (const char*)pp;
            f->fs_private = &devfs_driver_data;
            /*
             * Linux: /dev/tty is the controlling terminal. No ctty → ENXIO
             * (open fails). Do not fall back to the active VC — that made
             * dropbear's post-setsid open("/dev/tty") succeed and then ash
             * job-control spin against the VGA console.
             * /dev/std{in,out,err} keep the VC fallback for boot stdio.
             */
            if (si == 6) {
                thread_t *cur = thread_current();
                if (!cur) cur = thread_get_current_user();
                if (cur && cur->attached_pty >= 0 && cur->attached_pty < PTY_MAX) {
                    kfree((void*)f->path);
                    kfree(f);
                    if (pty_open_slave(cur->attached_pty, out_file) != 0)
                        return -1;
                    if (*out_file && !(*out_file)->fs_private)
                        (*out_file)->fs_private = &devfs_driver_data;
                    return 0;
                }
                if (!cur || cur->attached_tty < 0 || cur->attached_tty >= DEVFS_TTY_COUNT) {
                    kfree((void*)f->path);
                    kfree(f);
                    return -1;
                }
                f->driver_private = (void*)&dev_ttys[cur->attached_tty];
            } else if (si == 3 || si == 4 || si == 5) {
                thread_t *cur = thread_current();
                if (!cur) cur = thread_get_current_user();
                int tty_idx = (cur && cur->attached_tty >= 0) ? cur->attached_tty : devfs_get_active();
                if (tty_idx < 0 || tty_idx >= DEVFS_TTY_COUNT) tty_idx = 0;
                f->driver_private = (void*)&dev_ttys[tty_idx];
            } else {
                int *ptype = (int*)kmalloc(sizeof(int));
                if (!ptype) { kfree((void*)f->path); kfree(f); return -1; }
                *ptype = 0x80000000 | si;
                f->driver_private = (void*)ptype;
            }
            f->type = FS_TYPE_REG;
            f->size = 0;
            f->refcount = 1;
            /* /dev/ptmx — real Unix98 master (si==9). */
            if (si == 9) {
                kfree(f->driver_private);
                kfree((void *)f->path);
                kfree(f);
                if (pty_open_ptmx(out_file) != 0)
                    return -1;
                if (*out_file && !(*out_file)->fs_private)
                    (*out_file)->fs_private = &devfs_driver_data;
                return 0;
            }
            *out_file = f;
            return 0;
        }
    }
    /* Linux also exposes the multiplexer as /dev/pts/ptmx. */
    if (strcmp(path, "/dev/pts/ptmx") == 0) {
        if (pty_open_ptmx(out_file) != 0)
            return -1;
        if (*out_file && !(*out_file)->fs_private)
            (*out_file)->fs_private = &devfs_driver_data;
        return 0;
    }
    /* /dev/pts/N — Unix98 slave */
    if (strncmp(path, "/dev/pts/", 9) == 0 && path[9] >= '0' && path[9] <= '9') {
        int n = 0;
        for (const char *p = path + 9; *p >= '0' && *p <= '9'; p++)
            n = n * 10 + (*p - '0');
        if (pty_open_slave(n, out_file) != 0)
            return -1;
        if (*out_file && !(*out_file)->fs_private)
            (*out_file)->fs_private = &devfs_driver_data;
        return 0;
    }
    int tty = devfs_path_to_tty(path);
    if (tty < 0) return -1;
    struct fs_file *f = devfs_alloc_file(path, tty);
    if (!f) return -1;
    *out_file = f;
    return 0;
}

struct fs_file *devfs_open_direct(const char *path) {
    struct fs_file *f = NULL;
    if (devfs_open(path, &f) == 0) return f;
    return NULL;
}

static ssize_t devfs_read(struct fs_file *file, void *buf, size_t size, size_t offset) {
    if (pty_is_file(file)) {
        (void)offset;
        return pty_read(file, buf, size);
    }
    if (!file || !buf) return -1;
    if (file->path && strcmp(file->path, "/dev/input/mice") == 0) {
        (void)offset;
        return mouse_read_stream(buf, size);
    }
    if (evdev_is_file(file)) {
        (void)offset;
        return evdev_read(file, buf, size);
    }
    if (usb_is_devfs_file(file)) return usb_devfs_read(file, buf, size, offset);
    if (file->path && strcmp(file->path, "/dev/fb0") == 0) {
        if (!fbdev_is_active()) return -1;
        size_t flen = fbdev_byte_len();
        if (offset >= flen) return 0;
        if (offset + size > flen) size = flen - offset;
        fbdev_copy_to(buf, offset, size);
        return (ssize_t)size;
    }
    /* block device file handling: батч-чтение по 64 KB для стабильности при множестве операций */
    for (int bi = 0; bi < dev_block_count; bi++) {
        if (file->driver_private == &dev_blocks[bi]) {
            struct devfs_block *b = (struct devfs_block*)file->driver_private;
            unsigned long flags = 0;
            acquire_irqsave(&b->io_lock, &flags);
            uint64_t dev_size_bytes = (uint64_t)b->sectors * 512ULL;
            if (offset >= dev_size_bytes) { release_irqrestore(&b->io_lock, flags); return 0; }
            if ((uint64_t)offset + size > dev_size_bytes) size = (size_t)(dev_size_bytes - offset);
            uint32_t start_sector = (uint32_t)(offset / 512);
            uint32_t nsectors = (uint32_t)((offset + size + 511) / 512) - start_sector;
            size_t off_in_first = offset % 512;
            size_t copied = 0;
#define DEVFS_BLOCK_CHUNK_SECTORS 128
#define DEVFS_BLOCK_CHUNK_BYTES   (DEVFS_BLOCK_CHUNK_SECTORS * 512)
            void *chunk = kmalloc(DEVFS_BLOCK_CHUNK_BYTES);
            if (!chunk) { release_irqrestore(&b->io_lock, flags); return -1; }
            uint32_t s = 0;
            while (s < nsectors) {
                if (keyboard_ctrlc_pending()) {
                    keyboard_consume_ctrlc();
                    kfree(chunk);
                    release_irqrestore(&b->io_lock, flags);
                    return -1;
                }
                uint32_t chunk_sectors = nsectors - s;
                if (chunk_sectors > DEVFS_BLOCK_CHUNK_SECTORS) chunk_sectors = DEVFS_BLOCK_CHUNK_SECTORS;
                memset(chunk, 0, (size_t)chunk_sectors * 512);
                if (disk_read_sectors(b->device_id, b->start_lba + start_sector + s, chunk, chunk_sectors) != 0) {
                    kfree(chunk);
                    release_irqrestore(&b->io_lock, flags);
                    return -1;
                }
                uint8_t *src = (uint8_t*)chunk;
                for (uint32_t i = 0; i < chunk_sectors && copied < size; i++) {
                    size_t src_off = (s == 0 && i == 0) ? off_in_first : 0;
                    size_t seg = (size_t)(512 - (uint32_t)src_off);
                    if (seg > size - copied) seg = size - copied;
                    memcpy((uint8_t*)buf + copied, src + (size_t)(i * 512) + src_off, seg);
                    copied += seg;
                }
                s += chunk_sectors;
                if (s < nsectors) {
                    /* Never deschedule while still holding io_lock with IF=0:
                     * a peer spinning acquire_irqsave on the same lock would
                     * prevent any IRQ from firing and leave the holder
                     * stranded forever.  Release, yield, re-acquire. */
                    release_irqrestore(&b->io_lock, flags);
                    thread_yield();
                    acquire_irqsave(&b->io_lock, &flags);
                }
            }
            kfree(chunk);
            release_irqrestore(&b->io_lock, flags);
            return (ssize_t)copied;
        }
    }
    /* special devices via driver_private marker */
    if (file->driver_private) {
        int marker = *(int*)file->driver_private;
        if ((marker & 0x80000000) == 0x80000000) {
            int si = marker & 0x7FFFFFFF;
            switch (si) {
                case 0: return 0; /* /dev/null */
                case 1: memset(buf, 0, size); return (ssize_t)size; /* /dev/zero */
                case 2: { /* /dev/random: non-blocking like /dev/urandom (always generate) */
                    uint8_t *p = (uint8_t*)buf;
                    for (size_t i = 0; i < size; i++) {
                        devfs_rand_state ^= devfs_rand_state << 13;
                        devfs_rand_state ^= devfs_rand_state >> 17;
                        devfs_rand_state ^= devfs_rand_state << 5;
                        p[i] = (uint8_t)(devfs_rand_state & 0xFF);
                    }
                    return (ssize_t)size;
                }
                case 3: { /* /dev/stdin -> map to console tty */
                    /* Map /dev/stdin to the tty attached to current thread if present,
                       otherwise to the active console. */
                    thread_t *cur = thread_current();
                    int tty_idx = (cur && cur->attached_tty >= 0) ? cur->attached_tty : devfs_get_active();
                    struct devfs_tty *tstdin = &dev_ttys[tty_idx];
                    file->driver_private = (void*)tstdin;
                    break;
                }
                case 6: { /* /dev/tty -> map to controlling tty (same logic as stdin) */
                    thread_t *cur = thread_current();
                    int tty_idx = (cur && cur->attached_tty >= 0) ? cur->attached_tty : devfs_get_active();
                    struct devfs_tty *tstdin = &dev_ttys[tty_idx];
                    file->driver_private = (void*)tstdin;
                    break;
                }
                case 7: { /* /dev/urandom - non-blocking random */
                    uint8_t *p = (uint8_t*)buf;
                    for (size_t i=0;i<size;i++) {
                        devfs_rand_state ^= devfs_rand_state << 13;
                        devfs_rand_state ^= devfs_rand_state >> 17;
                        devfs_rand_state ^= devfs_rand_state << 5;
                        p[i] = (uint8_t)(devfs_rand_state & 0xFF);
                    }
                    return (ssize_t)size;
                }
                case 8: /* /dev/full reads identically to /dev/zero */
                    memset(buf, 0, size);
                    return (ssize_t)size;
                case 10: { /* /dev/kmsg — printk ring (byte offset) */
                    long n = klog_ring_read((char *)buf, size, offset);
                    return (ssize_t)n;
                }
                default: break;
            }
        }
    }
    /* Support reading from /dev/stdout and /dev/stderr ring buffers */
    if (file->path) {
        if (strcmp(file->path, "/dev/stdout") == 0 || strcmp(file->path, "/dev/stderr") == 0) {
            int which = (strcmp(file->path, "/dev/stdout") == 0) ? 0 : 1;
            stdio_ring_t *rb = &stdio_bufs[which];
            size_t got = 0;
            char *outp = (char*)buf;
            for (;;) {
                unsigned long flags = 0;
                acquire_irqsave(&rb->lock, &flags);
                if (rb->head != rb->tail) {
                    outp[got++] = rb->buf[rb->head];
                    rb->head = (rb->head + 1) % rb->cap;
                    /* wake writers not needed */
                    release_irqrestore(&rb->lock, flags);
                    if (got >= size) break;
                    continue;
                }
                /* empty: block current thread until data written */
                thread_t *cur = thread_current();
                if (cur && cur->tid != 0) {
                    if (rb->waiters_count < (int)(sizeof(rb->waiters)/sizeof(rb->waiters[0]))) {
                        rb->waiters[rb->waiters_count++] = (int)cur->tid;
                    }
                    release_irqrestore(&rb->lock, flags);
                    thread_block((int)cur->tid);
                    thread_yield();
                    if (cur->pending_signals & ~cur->saved_sig_mask)
                        return got > 0 ? (ssize_t)got : (ssize_t)-4;
                    continue;
                } else {
                    release_irqrestore(&rb->lock, flags);
                    break;
                }
            }
            return (ssize_t)got;
        }
    }
    /* directory read */
    if (file->type == FS_TYPE_DIR && file->driver_private) {
        devfs_dir_t *dh = (devfs_dir_t *)file->driver_private;
        if (!dh->is_dir)
            return -1;

        if (dh->kind == DEVFS_DIR_INPUT) {
            uint8_t *out = (uint8_t*)buf;
            size_t pos = 0;
            size_t written = 0;
            const char *names[16];
            uint8_t is_dirent_dir[16];
            int nent = 0;
            names[nent] = ".";
            is_dirent_dir[nent++] = 1;
            names[nent] = "..";
            is_dirent_dir[nent++] = 1;
            for (int ci = 0; ci < __atomic_load_n(&dev_char_count, __ATOMIC_ACQUIRE) && nent < 16; ci++) {
                const char *cpath = dev_chars[ci].path;
                if (strncmp(cpath, "/dev/input/", 11) != 0) continue;
                names[nent] = cpath + 11;
                is_dirent_dir[nent++] = 0;
            }
            for (int i = 0; i < nent; i++) {
                const char *nm = names[i];
                size_t namelen = strlen(nm);
                size_t rec_len = 8 + namelen;
                rec_len = (rec_len + 3) & ~3u;
                if (rec_len < sizeof(struct ext2_dir_entry)) rec_len = sizeof(struct ext2_dir_entry);
                if (pos + rec_len <= (size_t)offset) { pos += rec_len; continue; }
                if (written >= size) break;
                uint8_t tmp[64];
                memset(tmp, 0, sizeof(tmp));
                struct ext2_dir_entry de;
                memset(&de, 0, sizeof(de));
                de.inode = (uint32_t)(100 + i);
                de.rec_len = (uint16_t)rec_len;
                de.name_len = (uint8_t)namelen;
                de.file_type = is_dirent_dir[i] ? EXT2_FT_DIR : EXT2_FT_CHRDEV;
                memcpy(tmp, &de, 8);
                memcpy(tmp + 8, nm, namelen);
                size_t entry_off = ((size_t)offset > pos) ? (size_t)offset - pos : 0;
                size_t avail = size - written;
                size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
                if (tocopy > avail) tocopy = avail;
                memcpy(out + written, tmp + entry_off, tocopy);
                written += tocopy;
                pos += rec_len;
            }
            return (ssize_t)written;
        }

        if (dh->kind == DEVFS_DIR_EMPTY || dh->kind == DEVFS_DIR_PTS) {
            uint8_t *out = (uint8_t*)buf;
            size_t pos = 0;
            size_t written = 0;
            char slave_names[PTY_MAX][16];
            int nslaves = 0;
            int total;
            if (dh->kind == DEVFS_DIR_PTS)
                nslaves = pty_list_slaves(slave_names, PTY_MAX);
            total = 2 + nslaves;
            for (int i = 0; i < total; i++) {
                const char *nm = (i == 0) ? "." : (i == 1) ? ".." : slave_names[i - 2];
                size_t namelen = strlen(nm);
                size_t rec_len = 8 + namelen;
                rec_len = (rec_len + 3) & ~3u;
                if (rec_len < sizeof(struct ext2_dir_entry)) rec_len = sizeof(struct ext2_dir_entry);
                if (pos + rec_len <= (size_t)offset) { pos += rec_len; continue; }
                if (written >= size) break;
                uint8_t tmp[64];
                memset(tmp, 0, sizeof(tmp));
                struct ext2_dir_entry de;
                memset(&de, 0, sizeof(de));
                de.inode = (uint32_t)(200 + i);
                de.rec_len = (uint16_t)rec_len;
                de.name_len = (uint8_t)namelen;
                de.file_type = (i < 2) ? EXT2_FT_DIR : EXT2_FT_REG_FILE;
                memcpy(tmp, &de, 8);
                memcpy(tmp + 8, nm, namelen);
                size_t entry_off = ((size_t)offset > pos) ? (size_t)offset - pos : 0;
                size_t avail = size - written;
                size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
                if (tocopy > avail) tocopy = avail;
                memcpy(out + written, tmp + entry_off, tocopy);
                written += tocopy;
                pos += rec_len;
            }
            return (ssize_t)written;
        }

        if (dh->kind != DEVFS_DIR_ROOT)
            return -1;

        /* /dev root: unique top-level names (no nested paths, no duplicate dirs). */
        {
            char names[96][32];
            uint8_t is_dir[96];
            int nnames = 0;
#define DEVFS_ADD_NAME(nm, dirflag) do { \
                if (nnames >= 96) break; \
                int _dup = 0; \
                for (int _j = 0; _j < nnames; _j++) \
                    if (strcmp(names[_j], (nm)) == 0) { _dup = 1; break; } \
                if (_dup) break; \
                size_t _l = strlen(nm); \
                if (_l >= sizeof(names[0])) _l = sizeof(names[0]) - 1; \
                memcpy(names[nnames], (nm), _l); \
                names[nnames][_l] = '\0'; \
                is_dir[nnames] = (uint8_t)(dirflag); \
                nnames++; \
            } while (0)

            DEVFS_ADD_NAME(".", 1);
            DEVFS_ADD_NAME("..", 1);
            DEVFS_ADD_NAME("console", 0);
            for (int t = 1; t <= DEVFS_TTY_COUNT; t++) {
                char tn[8];
                tn[0] = 't'; tn[1] = 't'; tn[2] = 'y';
                if (t >= 10) { tn[3] = '1'; tn[4] = (char)('0' + t - 10); tn[5] = '\0'; }
                else { tn[3] = (char)('0' + t); tn[4] = '\0'; }
                DEVFS_ADD_NAME(tn, 0);
            }
            for (int si = 0; si < devfs_special_count; si++)
                DEVFS_ADD_NAME(devfs_special_names[si], 0);
            for (int di = 0; di < devfs_subdir_count; di++)
                DEVFS_ADD_NAME(devfs_subdir_names[di], 1);
            for (int bi = 0; bi < dev_block_count; bi++) {
                const char *path = dev_blocks[bi].path;
                if (strncmp(path, "/dev/", 5) != 0) continue;
                const char *rest = path + 5;
                if (strchr(rest, '/')) continue;
                DEVFS_ADD_NAME(rest, 0);
            }
            for (int ci = 0; ci < __atomic_load_n(&dev_char_count, __ATOMIC_ACQUIRE); ci++) {
                const char *path = dev_chars[ci].path;
                if (strncmp(path, "/dev/", 5) != 0) continue;
                const char *rest = path + 5;
                if (strchr(rest, '/')) continue;
                DEVFS_ADD_NAME(rest, 0);
            }
#undef DEVFS_ADD_NAME

            uint8_t *out = (uint8_t*)buf;
            size_t pos = 0;
            size_t written = 0;
            for (int i = 0; i < nnames; i++) {
                const char *nm = names[i];
                size_t namelen = strlen(nm);
                size_t rec_len = 8 + namelen;
                rec_len = (rec_len + 3) & ~3u;
                if (rec_len < sizeof(struct ext2_dir_entry)) rec_len = sizeof(struct ext2_dir_entry);
                if (pos + rec_len <= (size_t)offset) { pos += rec_len; continue; }
                if (written >= size) break;
                uint8_t tmp[64];
                if (rec_len > sizeof(tmp)) { pos += rec_len; continue; }
                memset(tmp, 0, rec_len);
                struct ext2_dir_entry de;
                memset(&de, 0, sizeof(de));
                de.inode = (uint32_t)(i + 1);
                de.rec_len = (uint16_t)rec_len;
                de.name_len = (uint8_t)namelen;
                de.file_type = is_dir[i] ? EXT2_FT_DIR : EXT2_FT_REG_FILE;
                memcpy(tmp, &de, 8);
                memcpy(tmp + 8, nm, namelen);
                size_t entry_off = ((size_t)offset > pos) ? (size_t)offset - pos : 0;
                size_t avail = size - written;
                size_t tocopy = rec_len > entry_off ? rec_len - entry_off : 0;
                if (tocopy > avail) tocopy = avail;
                memcpy(out + written, tmp + entry_off, tocopy);
                written += tocopy;
                pos += rec_len;
            }
            return (ssize_t)written;
        }
    }
    /* regular device read (tty) */
    struct devfs_tty *t = (struct devfs_tty*)file->driver_private;
    if (!t) return -1;
    size_t got = 0;
    char *out = (char*)buf;
    while (got < size) {
        unsigned long flags = 0;
        acquire_irqsave(&t->in_lock, &flags);
        int is_canonical = (t->term_lflag & TTY_ICANON) ? 1 : 0;
        uint8_t vtime = t->term_vtime;
        int c = -1;
        if (is_canonical) {
            /* Linux: do not return a partial cooked line. That turned CR
             * (before NL) into bash's $'\r' command. */
            int have_eol = 0;
            tty_drain_irq_ovf_locked(t);
            int n = t->in_count;
            int idx = t->in_head;
            for (int k = 0; k < n; k++) {
                if ((unsigned char)t->inbuf[idx] == '\n') {
                    have_eol = 1;
                    break;
                }
                idx = (idx + 1) % (int)sizeof(t->inbuf);
            }
            if (t->unget_char == '\n')
                have_eol = 1;
            if (have_eol)
                c = tty_take_inbyte_locked(t);
        } else {
            c = tty_take_inbyte_locked(t);
        }
        if (c >= 0) {
            /* ICRNL already applied at receive (Linux n_tty). Echo is done
             * on input so a leftover CSI state cannot hide the next letter. */
            release_irqrestore(&t->in_lock, flags);
            out[got++] = (char)c;
            g_diag_consumed++;
            if (is_canonical) {
                if ((unsigned char)c == '\n') break;
                continue;
            }
            break;
        }
        /* no data: block current thread until pushed */
        thread_t* cur = thread_current();
        if (cur) {
            if (!is_canonical && t->term_vmin == 0 && vtime == 0) {
                release_irqrestore(&t->in_lock, flags);
                return (ssize_t)got;
            }
            /* Linux O_NONBLOCK (0x800): apt dpkg FlushSTDIN loops until EAGAIN. */
            if (file->flags & 0x800) {
                release_irqrestore(&t->in_lock, flags);
                return got > 0 ? (ssize_t)got : (ssize_t)-11;
            }
            /* If current is main kernel thread (tid 0), fall back to direct blocking kgetc */
            if (cur->tid == 0) {
                release_irqrestore(&t->in_lock, flags);
                char kc = kgetc();
                if (kc == '\r') kc = '\n';
                /* deliver character (including backspace) to userspace and do not echo here */
                out[got++] = kc;
                if (kc == '\n') break;
                continue;
            }
            /* add to waiters if not already */
            int tid = (int)cur->tid;
            int already = 0;
            for (int i = 0; i < t->waiters_count; i++) if (t->waiters[i] == tid) { already = 1; break; }
            int registered = already;
            if (!already && t->waiters_count < (int)(sizeof(t->waiters)/sizeof(t->waiters[0]))) {
                t->waiters[t->waiters_count++] = tid;
                registered = 1;
            }
            /* ISR may have parked bytes in irq_ovf while we held in_lock. */
            if (tty_pending_locked(t) > 0) {
                release_irqrestore(&t->in_lock, flags);
                continue;
            }
            if (tid == thread_get_init_user_tid())
                kprintf("pid1: waiting for tty input\n");
            if (!registered) {
                /*
                 * waiters[] is full.  Never sleep unregistered: the keyboard
                 * ISR only wakes the listed tids, so this thread would sleep
                 * forever.  Fall back to a short timed block; the loop then
                 * re-checks the buffer and retries the registration until a
                 * slot opens (Linux add_wait_queue cannot fail that way).
                 */
                release_irqrestore(&t->in_lock, flags);
                thread_block_with_timeout((int)cur->tid, TTY_WAIT_FULL_FALLBACK_MS);
                thread_yield();
            } else {
                /*
                 * Registered.  Block while STILL holding in_lock so that a
                 * keyboard push that takes the same lock (devfs_tty_push_input,
                 * push_seq, the SIGINT branch of push_input_noblock) cannot
                 * interleave between the pending check above and the BLOCKED
                 * state: it would thread_unblock a RUNNING task — a no-op —
                 * and leave the reader blocked forever although bytes are in
                 * the buffer (lost wakeup).
                 *
                 * The ISR lock-free fallback (push_input_noblock try_acquire
                 * failure) parks the byte in irq_ovf and wakes waiters without
                 * in_lock; it can still miss this thread while it is RUNNING.
                 * So re-check pending AFTER state=BLOCKED and wake ourselves:
                 * parked bytes are never left unread.  tty_pending_locked()
                 * drains irq_ovf into inbuf first, so nothing escapes.
                 */
                if (!is_canonical && vtime > 0 && got == 0)
                    thread_block_with_timeout((int)cur->tid, (uint32_t)vtime * 100u);
                else
                    thread_block((int)cur->tid);
                if (tty_pending_locked(t) > 0)
                    thread_unblock((int)cur->tid);
                release_irqrestore(&t->in_lock, flags);
                thread_yield();
            }
            /* Woke: if still no data but have pending SIGINT (Ctrl+C), return EINTR
               so read() returns and maybe_deliver_pending_signal can terminate the process. */
            acquire_irqsave(&t->in_lock, &flags);
            if (tty_pending_locked(t) == 0) {
                thread_t *me = thread_current();
                if (me && (me->pending_signals & ~me->saved_sig_mask)) {
                    release_irqrestore(&t->in_lock, flags);
                    return got > 0 ? (ssize_t)got : (ssize_t)-4; /* -EINTR */
                }
                if (!is_canonical && vtime > 0) {
                    release_irqrestore(&t->in_lock, flags);
                    return (ssize_t)got;
                }
            }
            release_irqrestore(&t->in_lock, flags);
            /* when unblocked with data, loop to try again */
            continue;
        } else {
            release_irqrestore(&t->in_lock, flags);
            return (ssize_t)got;
        }
    }
    return (ssize_t)got;
}

static ssize_t devfs_write(struct fs_file *file, const void *buf, size_t size, size_t offset) {
    if (pty_is_file(file)) {
        (void)offset;
        return pty_write(file, buf, size);
    }
    if (!file || !buf) return -1;
    if (file->path && strcmp(file->path, "/dev/input/mice") == 0) {
        (void)offset;
        return (ssize_t)size;
    }
    if (evdev_is_file(file)) {
        (void)offset;
        (void)buf;
        return (ssize_t)size;
    }
    if (usb_is_devfs_file(file)) return usb_devfs_write(file, buf, size, offset);
    if (file->path && strcmp(file->path, "/dev/fb0") == 0) {
        if (!fbdev_is_active()) return -1;
        size_t flen = fbdev_byte_len();
        if (offset >= flen) return -1;
        if (offset + size > flen) size = flen - offset;
        fbdev_copy_from(offset, buf, size);
        return (ssize_t)size;
    }
    /* special devices via driver_private marker: handle /dev/null, /dev/zero, /dev/random writes */
    if (file->driver_private) {
        uintptr_t dp = (uintptr_t)file->driver_private;
        if (!(dp >= (uintptr_t)&dev_ttys[0] && dp < (uintptr_t)&dev_ttys[DEVFS_TTY_COUNT])) {
            /* likely a marker pointer */
            int marker = *(int*)file->driver_private;
            if ((marker & 0x80000000) == 0x80000000) {
                int si = marker & 0x7FFFFFFF;
                switch (si) {
                    case 0: /* /dev/null */ return (ssize_t)size;
                    case 1: /* /dev/zero */ return (ssize_t)size;
                    case 2: /* /dev/random - mix written bytes into RNG state and accept */
                    {
                        const uint8_t *p = (const uint8_t*)buf;
                        for (size_t i = 0; i < size; i++) {
                            devfs_rand_state ^= (uint32_t)p[i];
                            devfs_rand_state = (devfs_rand_state << 5) | (devfs_rand_state >> 27);
                        }
                        /* increase entropy estimate and wake any random waiters */
                        devfs_entropy += (uint32_t)size;
                        if (devfs_random_waiters_count > 0) {
                            for (int wi = 0; wi < devfs_random_waiters_count; wi++) {
                                int tid = devfs_random_waiters[wi];
                                if (tid >= 0) thread_unblock(tid);
                            }
                            devfs_random_waiters_count = 0;
                        }
                        return (ssize_t)size;
                    }
                    case 8: /* /dev/full: Linux returns ENOSPC for every write */
                        return -28;
                    case 10: /* /dev/kmsg — userspace printk inject */
                        klog_user_write((const char *)buf, size);
                        return (ssize_t)size;
                    default: break;
                }
            }
        }
    }
    /* block device write: чанками по 64 KB, чтобы не исчерпывать кучу и не зависать */
    for (int bi = 0; bi < dev_block_count; bi++) {
        if (file->driver_private == &dev_blocks[bi]) {
            struct devfs_block *b = (struct devfs_block*)file->driver_private;
            unsigned long flags = 0;
            acquire_irqsave(&b->io_lock, &flags);
            uint64_t dev_size_bytes = (uint64_t)b->sectors * 512ULL;
            if (offset >= dev_size_bytes) { release_irqrestore(&b->io_lock, flags); return -1; }
            if ((uint64_t)offset + size > dev_size_bytes) size = (size_t)(dev_size_bytes - offset);
            uint32_t start_sector = (uint32_t)(offset / 512);
            uint32_t nsectors = (uint32_t)((offset + size + 511) / 512) - start_sector;
            size_t off_in_first = offset % 512;
#define DEVFS_WRITE_CHUNK_SECTORS 128
#define DEVFS_WRITE_CHUNK_BYTES   (DEVFS_WRITE_CHUNK_SECTORS * 512)
            void *tmp = kmalloc(DEVFS_WRITE_CHUNK_BYTES);
            if (!tmp) { release_irqrestore(&b->io_lock, flags); return -1; }
            size_t written = 0;
            uint32_t cur_sector = 0;
            while (cur_sector < nsectors) {
                if (keyboard_ctrlc_pending()) {
                    keyboard_consume_ctrlc();
                    kfree(tmp);
                    release_irqrestore(&b->io_lock, flags);
                    return -1;
                }
                uint32_t chunk_sectors = nsectors - cur_sector;
                if (chunk_sectors > DEVFS_WRITE_CHUNK_SECTORS) chunk_sectors = DEVFS_WRITE_CHUNK_SECTORS;
                size_t merge_off = (cur_sector == 0) ? off_in_first : 0;
                size_t merge_max = (size_t)chunk_sectors * 512 - merge_off;
                size_t merge_len = size - written;
                if (merge_len > merge_max) merge_len = merge_max;
                if (disk_update_sectors(b->device_id, b->start_lba + start_sector + cur_sector,
                                        tmp, chunk_sectors, merge_off,
                                        (const uint8_t*)buf + written, merge_len) != 0) {
                    kfree(tmp);
                    release_irqrestore(&b->io_lock, flags);
                    return -1;
                }
                written += merge_len;
                cur_sector += chunk_sectors;
                if (cur_sector < nsectors) {
                    release_irqrestore(&b->io_lock, flags);
                    thread_yield();
                    acquire_irqsave(&b->io_lock, &flags);
                }
            }
            kfree(tmp);
            release_irqrestore(&b->io_lock, flags);
            return (ssize_t)size;
        }
    }
    /* Resolve driver_private: it may be either a pointer into dev_ttys (tty handle)
       or a pointer to an allocated int marker for special devices (/dev/null, /dev/stdout, etc). */
    void *dp = file->driver_private;
    if (!dp) return -1;
    struct devfs_tty *t = NULL;
    uintptr_t p = (uintptr_t)dp;
    if (p >= (uintptr_t)&dev_ttys[0] && p < (uintptr_t)&dev_ttys[DEVFS_TTY_COUNT]) {
        /* already a tty pointer */
        t = (struct devfs_tty*)dp;
    } else {
        /* assume marker pointer (allocated int) */
        int marker = *(int*)dp;
        if ((marker & 0x80000000) == 0x80000000) {
            int si = marker & 0x7FFFFFFF;
            if (si == 4 || si == 5) { /* stdout or stderr */
                thread_t *cur = thread_current();
                int tty = (cur && cur->attached_tty >= 0) ? cur->attached_tty : devfs_get_active();
                t = &dev_ttys[tty];
                /* update file handle to point directly to tty to avoid repeated marker derefs */
                file->driver_private = (void*)t;
            } else if (si == 3 || si == 6) {
                /* /dev/stdin used for writing — map to console tty */
                thread_t *cur = thread_current();
                int tty = (cur && cur->attached_tty >= 0) ? cur->attached_tty : devfs_get_active();
                t = &dev_ttys[tty];
                file->driver_private = (void*)t;
            } else {
                /* other special devices are not writable here */
                return -1;
            }
        } else {
            return -1;
        }
    }
    if (!t) return -1;
    return devfs_tty_write_stream(t, (const char *)buf, size, file->path);
}

/* ANSI orders colors as black/red/green/yellow/blue/magenta/cyan/white;
 * the VGA palette used by fbcon stores them in RGB order. Bit 3 selects the
 * bright half. fastfetch's Colors module prints 40-47 and 100-107 as two
 * swatch rows, so both halves must stay distinct. */
static uint8_t devfs_sgr_fg_to_vga(int ansi, int bright) {
    static const uint8_t ansi_to_vga[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
    return (uint8_t)(ansi_to_vga[ansi & 7] | (bright ? 8 : 0));
}

static uint8_t devfs_sgr_bg_to_vga(int ansi, int bright) {
    static const uint8_t ansi_to_vga[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
    return (uint8_t)(ansi_to_vga[ansi & 7] | (bright ? 8 : 0));
}

static ssize_t devfs_tty_write_stream(struct devfs_tty *t, const char *s,
                                      size_t size, const char *path) {
    if (!t || !s) return -1;
    int idx = t->id;
    if (idx == devfs_active)
        serial_console_write(s, size);
    /* Keep parsing into the tty's backing store, but never paint glyphs,
     * cursor moves or scroll operations into a userspace-owned framebuffer. */
    int tty_on_vga_batch = (idx == devfs_active && !video_kd_graphics());
    unsigned long out_flags = 0;
    acquire_irqsave(&t->out_lock, &out_flags);
    tty_on_vga_batch = (idx == devfs_active && !video_kd_graphics());
    if (tty_on_vga_batch)
        console_begin_tty_batch();
    for (size_t i = 0; i < size; i++) {
        /* Do not mask interrupts for an arbitrarily large userspace write.
         * Parser state lives in the tty and survives these lock boundaries. */
        if (i && (i % 64u) == 0) {
            if (tty_on_vga_batch) {
                console_set_cursor(t->cursor_x, t->cursor_y);
                console_end_tty_batch();
            }
            release_irqrestore(&t->out_lock, out_flags);
            acquire_irqsave(&t->out_lock, &out_flags);
            tty_on_vga_batch = (idx == devfs_active && !video_kd_graphics());
            if (tty_on_vga_batch)
                console_begin_tty_batch();
        }
        /* IRQs stay masked for this whole paint; drain the PS/2 controller
         * periodically so a key burst during a long redraw isn't lost to FIFO
         * overflow (arrows/Home on wrapped lines). */
        if ((i & 0x0Fu) == 0)
            keyboard_poll_drain();
        char ch = s[i];
        {
            const int tty_on_vga = tty_on_vga_batch;
            /* Parse ANSI for every VC; drive VGA only when this tty is visible. */
            struct devfs_tty *tty = t;
            unsigned char uc = (unsigned char)ch;

            /* CAN/SUB cancel any ECMA-48 control sequence. */
            if (uc == 0x18 || uc == 0x1A) {
                devfs_tty_vt_reset(tty);
                continue;
            }

            /* OSC and DCS/SOS/PM/APC strings end only at BEL or ST (ESC \). */
            if (uc == 0x07) {
                if (tty->ansi_escape_state == DEVFS_VT_OSC ||
                    tty->ansi_escape_state == DEVFS_VT_OSC_ESC)
                    devfs_tty_vt_reset(tty);
                continue;
            }
            if (tty->ansi_escape_state == DEVFS_VT_OSC) {
                if (uc == 0x1B)
                    tty->ansi_escape_state = DEVFS_VT_OSC_ESC;
                continue;
            }
            if (tty->ansi_escape_state == DEVFS_VT_OSC_ESC) {
                if (ch == '\\')
                    devfs_tty_vt_reset(tty);
                else if (uc != 0x1B)
                    tty->ansi_escape_state = DEVFS_VT_OSC;
                continue;
            }
            if (tty->ansi_escape_state == DEVFS_VT_STRING) {
                if (uc == 0x1B)
                    tty->ansi_escape_state = DEVFS_VT_STRING_ESC;
                continue;
            }
            if (tty->ansi_escape_state == DEVFS_VT_STRING_ESC) {
                if (ch == '\\')
                    devfs_tty_vt_reset(tty);
                else if (uc != 0x1B)
                    tty->ansi_escape_state = DEVFS_VT_STRING;
                continue;
            }

            /* ESC restarts parsing even in an incomplete CSI. */
            if (uc == 0x1B) {
                tty->ansi_escape_state = DEVFS_VT_ESCAPE;
                continue;
            }

            /*
             * Linux VT executes ordinary C0 controls without turning them into
             * glyphs.  State survives write boundaries, but a complete write
             * is serialized by out_lock within each bounded batch.
             */
            if (uc == 0x00 || uc == 0x7F)
                continue;
            if (uc == '\b' || uc == '\t' || uc == '\n' || uc == '\r' ||
                uc == 0x0B || uc == 0x0C) {
                if (uc == '\n' && (tty->term_oflag & TTY_OPOST) &&
                    (tty->term_oflag & TTY_ONLCR))
                    devfs_tty_emit_byte(tty, tty_on_vga, '\r');
                devfs_tty_emit_byte(tty, tty_on_vga, uc);
                continue;
            }
            if (uc == 0x0E) {
                tty->acs_mode = tty->g0_is_acs ? 1 : 0;
                continue;
            }
            if (uc == 0x0F) {
                tty->acs_mode = 0;
                continue;
            }
            if (uc < 0x20)
                continue;

            if (tty->ansi_escape_state == DEVFS_VT_GROUND) {
                devfs_tty_emit_byte(tty, tty_on_vga, (uint8_t)ch);
            } else if (tty->ansi_escape_state == DEVFS_VT_ESCAPE) {
                if (ch == '[') {
                    tty->ansi_escape_state = DEVFS_VT_CSI;
                    tty->ansi_csi_private = 0;
                    tty->ansi_param_count = 0;
                    tty->ansi_current_param = 0;
                } else if (ch == 'O') {
                    tty->ansi_escape_state = DEVFS_VT_SS3;
                } else if (ch == ')') {
                    tty->ansi_escape_state = DEVFS_VT_G1_SELECT;
                } else if (ch == '(') {
                    tty->ansi_escape_state = DEVFS_VT_G0_SELECT;
                } else if (ch == ']') {
                    tty->ansi_escape_state = DEVFS_VT_OSC;
                } else if (ch == 'P' || ch == 'X' || ch == '^' || ch == '_') {
                    tty->ansi_escape_state = DEVFS_VT_STRING;
                } else if (ch == 'c') {
                    /* RIS: reset the virtual console to its initial state. */
                    tty->current_attr = GRAY_ON_BLACK;
                    tty->ansi_bold = 0;
                    tty->attr_reverse = 0;
                    tty->g0_is_acs = 0;
                    tty->acs_mode = 0;
                    tty->insert_mode = 0;
                    tty->ansi_csi_private = 0;
                    tty->ansi_param_count = 0;
                    tty->ansi_current_param = 0;
                    devfs_tty_init_scroll(tty);
                    devfs_tty_clear_backing_fast(tty, tty->current_attr);
                    tty->cursor_x = 0;
                    tty->cursor_y = 0;
                    tty->need_wrap = 0;
                    devfs_tty_vt_reset(tty);
                    if (tty_on_vga) {
                        console_clear_screen_attr(tty->current_attr);
                        console_set_cursor(0, 0);
                    }
                } else if (ch == '7') {
                    /* DECSC: save cursor position (apk progress bar uses \e7/\e8). */
                    tty->dec_saved_x = tty->cursor_x;
                    tty->dec_saved_y = tty->cursor_y;
                    devfs_tty_vt_reset(tty);
                } else if (ch == '8') {
                    /* DECRC: restore cursor position. */
                    tty->cursor_x = tty->dec_saved_x;
                    tty->cursor_y = tty->dec_saved_y;
                    tty->need_wrap = 0;
                    if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                    devfs_tty_vt_reset(tty);
                } else {
                    /* A syntactically complete but unsupported ESC function. */
                    devfs_tty_vt_reset(tty);
                }
            } else if (tty->ansi_escape_state == DEVFS_VT_G1_SELECT) {
                if (ch == '0')
                    tty->g0_is_acs = 1;
                else if (ch == 'B')
                    tty->g0_is_acs = 0;
                devfs_tty_vt_reset(tty);
            } else if (tty->ansi_escape_state == DEVFS_VT_G0_SELECT) {
                /* G0 select via ESC ( X : treat 0 as ACS table, B as ASCII */
                if (ch == '0')
                    tty->g0_is_acs = 1;
                else if (ch == 'B')
                    tty->g0_is_acs = 0;
                devfs_tty_vt_reset(tty);
            } else if (tty->ansi_escape_state == DEVFS_VT_SS3) {
                /* SS3: single final byte (e.g. A=up, B=down, C=right, D=left) */
                unsigned char fc = (unsigned char)ch;
                if (fc == 'A') {
                    if (tty->cursor_y > 0) tty->cursor_y--;
                    if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                } else if (fc == 'B') {
                    uint32_t tty_rows = devfs_tty_rows();
                    if (tty->cursor_y + 1 < tty_rows) tty->cursor_y++;
                    if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                } else if (fc == 'C') {
                    uint32_t tty_cols = devfs_tty_cols();
                    if (tty->cursor_x + 1 < tty_cols) tty->cursor_x++;
                    if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                } else if (fc == 'D') {
                    if (tty->cursor_x > 0) tty->cursor_x--;
                    if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                }
                tty->need_wrap = 0;
                devfs_tty_vt_reset(tty);
            } else if (tty->ansi_escape_state == DEVFS_VT_CSI) {
                /* ECMA-48 CSI: parameters 30-3f, intermediates 20-2f, final 40-7e. */
                if (ch >= '0' && ch <= '9') {
                    if (tty->ansi_current_param < 100000)
                        tty->ansi_current_param =
                            tty->ansi_current_param * 10 + (ch - '0');
                } else if (uc >= 0x3C && uc <= 0x3F) {
                    tty->ansi_csi_private = 1;
                } else if (ch == ';') {
                    if (tty->ansi_param_count < (int)(sizeof(tty->ansi_param)/sizeof(tty->ansi_param[0]))) {
                        tty->ansi_param[tty->ansi_param_count++] = tty->ansi_current_param;
                    }
                    tty->ansi_current_param = 0;
                } else if (ch == ':' || (uc >= 0x20 && uc <= 0x2F)) {
                    /* Unsupported sub-parameters/intermediates are consumed. */
                } else if (uc >= 0x40 && uc <= 0x7E) {
                    /* final byte of CSI */
                    if (tty->ansi_param_count < (int)(sizeof(tty->ansi_param)/sizeof(tty->ansi_param[0]))) {
                        tty->ansi_param[tty->ansi_param_count++] = tty->ansi_current_param;
                    }
                    unsigned char final_byte = (unsigned char)ch;
                    if (final_byte == 'm') {
                        /* SGR - color + reverse (ncurses/htop) */
                        if (tty->ansi_param_count == 0) {
                            tty->current_attr = GRAY_ON_BLACK;
                            tty->ansi_bold = 0;
                            tty->attr_reverse = 0;
                        } else {
                            int bright = tty->ansi_bold ? 1 : 0;
                            /* Bit 7 is VGA blink; Linux console uses it for
                             * bright backgrounds (fastfetch sets SGR 5). */
                            int blink = (tty->current_attr & 0x80) ? 1 : 0;
                            for (int pi = 0; pi < tty->ansi_param_count; pi++) {
                                int code = tty->ansi_param[pi];
                                if (code == 38 || code == 48) {
                                    if (pi + 2 < tty->ansi_param_count &&
                                        tty->ansi_param[pi + 1] == 5)
                                        pi += 2;
                                    continue;
                                }
                                int fg = tty->current_attr & 0x0F;
                                int bg = (tty->current_attr >> 4) & 0x0F;
                                if (code == 0) {
                                    fg = 7;
                                    bg = 0;
                                    bright = 0;
                                    blink = 0;
                                    tty->attr_reverse = 0;
                                } else if (code == 1) {
                                    bright = 1;
                                } else if (code == 5) {
                                    blink = 1;
                                } else if (code == 22) {
                                    bright = 0;
                                } else if (code == 25) {
                                    blink = 0;
                                } else if (code == 7) {
                                    tty->attr_reverse = 1;
                                } else if (code == 27) {
                                    tty->attr_reverse = 0;
                                } else if (code == 39) {
                                    fg = devfs_sgr_fg_to_vga(7, bright);
                                } else if (code == 49) {
                                    bg = 0;
                                } else if (code >= 30 && code <= 37) {
                                    fg = devfs_sgr_fg_to_vga(code - 30, bright);
                                } else if (code >= 90 && code <= 97) {
                                    fg = devfs_sgr_fg_to_vga(code - 90, 1);
                                } else if (code >= 40 && code <= 47) {
                                    bg = devfs_sgr_bg_to_vga(code - 40, 0);
                                } else if (code >= 100 && code <= 107) {
                                    bg = devfs_sgr_bg_to_vga(code - 100, 1);
                                }
                                tty->current_attr = (uint8_t)((bg << 4) | fg);
                            }
                            if (tty->attr_reverse) {
                                uint8_t fg = tty->current_attr & 0x0F;
                                uint8_t bg = (tty->current_attr >> 4) & 0x0F;
                                tty->current_attr = (uint8_t)((fg << 4) | bg);
                            }
                            if (blink)
                                tty->current_attr |= 0x80u;
                            tty->ansi_bold = bright ? 1 : 0;
                        }
                    } else if (final_byte == 'G') {
                        int col = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                      ? tty->ansi_param[0] : 1;
                        uint32_t tty_cols = devfs_tty_cols();
                        if ((uint32_t)col > tty_cols) col = (int)tty_cols;
                        tty->cursor_x = (uint32_t)col - 1u;
                        tty->need_wrap = 0;
                        if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (final_byte == 'd') {
                        int row = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                      ? tty->ansi_param[0] : 1;
                        uint32_t tty_rows = devfs_tty_rows();
                        if ((uint32_t)row > tty_rows) row = (int)tty_rows;
                        tty->cursor_y = (uint32_t)row - 1u;
                        tty->need_wrap = 0;
                        if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (final_byte == 'E') {
                        int n = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                    ? tty->ansi_param[0] : 1;
                        uint32_t tty_rows = devfs_tty_rows();
                        tty->cursor_x = 0;
                        tty->need_wrap = 0;
                        if (tty->cursor_y + (uint32_t)n < tty_rows)
                            tty->cursor_y += (uint32_t)n;
                        else
                            tty->cursor_y = tty_rows - 1;
                        if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (final_byte == 'F') {
                        int n = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                    ? tty->ansi_param[0] : 1;
                        tty->cursor_x = 0;
                        tty->need_wrap = 0;
                        if ((int)tty->cursor_y >= n)
                            tty->cursor_y -= (uint32_t)n;
                        else
                            tty->cursor_y = 0;
                        if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (final_byte == 's') {
                        tty->dec_saved_x = tty->cursor_x;
                        tty->dec_saved_y = tty->cursor_y;
                    } else if (final_byte == 'u') {
                        tty->cursor_x = tty->dec_saved_x;
                        tty->cursor_y = tty->dec_saved_y;
                        tty->need_wrap = 0;
                        if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (final_byte == 'H' || final_byte == 'f') {
                        /* Cursor position: ESC [ <row> ; <col> H (1-based) */
                        int row = 1, col = 1;
                        if (tty->ansi_param_count >= 1) row = tty->ansi_param[0];
                        if (tty->ansi_param_count >= 2) col = tty->ansi_param[1];
                        if (row < 1) row = 1;
                        if (col < 1) col = 1;
                        uint32_t tty_rows = devfs_tty_rows();
                        uint32_t tty_cols = devfs_tty_cols();
                        if ((uint32_t)row > tty_rows) row = (int)tty_rows;
                        if ((uint32_t)col > tty_cols) col = (int)tty_cols;
                        tty->cursor_y = row - 1;
                        tty->cursor_x = col - 1;
                        tty->need_wrap = 0;
                        if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (final_byte == 'J') {
                        int param = (tty->ansi_param_count > 0) ? tty->ansi_param[0] : 0;
                        if (param == 2 || param == 3) {
                            /* ED never moves the cursor.  Mode 3 also clears
                             * scrollback; there is no scrollback buffer yet. */
                            uint32_t saved_x = tty->cursor_x;
                            uint32_t saved_y = tty->cursor_y;
                            devfs_tty_clear_backing_fast(tty, tty->current_attr);
                            tty->cursor_x = saved_x;
                            tty->cursor_y = saved_y;
                            if (tty_on_vga) {
                                console_clear_screen_attr(tty->current_attr);
                                console_set_cursor(saved_x, saved_y);
                            }
                        } else if (param == 0) {
                            /* Clear from cursor to end of screen */
                            uint32_t cy = tty->cursor_y;
                            uint32_t tty_rows = devfs_tty_rows();
                            uint32_t tty_cols = devfs_tty_cols();
                            for (uint32_t ry = cy; ry < tty_rows; ry++) {
                                uint32_t x0 = (ry == cy) ? tty->cursor_x : 0;
                                uint32_t x1 = tty_cols - 1;
                                for (uint32_t rx = x0; rx <= x1; rx++) {
                                    if (tty->screen)
                                        tty_cell_store(tty->screen, ry * tty_cols + rx, (uint16_t)' ', tty->current_attr);
                                }
                                if (tty_on_vga) console_clear_line_segment((uint32_t)x0, x1, ry, tty->current_attr);
                            }
                            if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                        } else if (param == 1) {
                            /* Clear from start of screen to cursor */
                            uint32_t cy = tty->cursor_y;
                            uint32_t tty_cols = devfs_tty_cols();
                            for (uint32_t ry = 0; ry <= cy; ry++) {
                                uint32_t x0 = 0;
                                uint32_t x1 = (ry == cy) ? tty->cursor_x : tty_cols - 1;
                                for (uint32_t rx = x0; rx <= x1; rx++) {
                                    if (tty->screen)
                                        tty_cell_store(tty->screen, ry * tty_cols + rx, (uint16_t)' ', tty->current_attr);
                                }
                                if (tty_on_vga) console_clear_line_segment(x0, x1, ry, tty->current_attr);
                            }
                            if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                        }
                        tty->need_wrap = 0;
                    } else if (final_byte == 'K') {
                        /* Erase in line: 0=from cursor to EOL, 1=BOL to cursor, 2=whole line.
                         * EL never moves the cursor; ncurses relies on this when repainting rows. */
                        int param = (tty->ansi_param_count > 0) ? tty->ansi_param[0] : 0;
                        uint32_t saved_x = tty->cursor_x;
                        uint32_t saved_y = tty->cursor_y;
                        uint32_t cy = tty->cursor_y;
                        uint32_t tty_cols = devfs_tty_cols();
                        if (tty_cols > 0) {
                            uint32_t x0 = 0, x1 = tty_cols - 1;
                            if (param == 0)
                                x0 = tty->cursor_x;
                            else if (param == 1)
                                x1 = tty->cursor_x;
                            if (x0 >= tty_cols)
                                x0 = tty_cols - 1;
                            if (x1 >= tty_cols)
                                x1 = tty_cols - 1;
                            if (tty->screen) {
                                for (uint32_t rx = x0; rx <= x1; rx++) {
                                    tty_cell_store(tty->screen, cy * tty_cols + rx, (uint16_t)' ', tty->current_attr);
                                }
                            }
                            if (tty_on_vga)
                                console_clear_line_segment(x0, x1, cy, tty->current_attr);
                        }
                        tty->cursor_x = saved_x;
                        tty->cursor_y = saved_y;
                        tty->need_wrap = 0;
                        if (tty_on_vga)
                            console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (final_byte == 'A' || final_byte == 'B' || final_byte == 'C' || final_byte == 'D') {
                        /* Cursor movement: CUU A=up, CUD B=down, CUF C=forward/right, CUB D=back/left */
                        int n = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0) ? tty->ansi_param[0] : 1;
                        if (final_byte == 'A') {
                            if ((int)tty->cursor_y >= n) tty->cursor_y -= n; else tty->cursor_y = 0;
                        } else if (final_byte == 'B') {
                            uint32_t tty_rows = devfs_tty_rows();
                            if (tty->cursor_y + (uint32_t)n < tty_rows) tty->cursor_y += (uint32_t)n; else tty->cursor_y = tty_rows - 1;
                        } else if (final_byte == 'C') {
                            uint32_t tty_cols = devfs_tty_cols();
                            if (tty->cursor_x + (uint32_t)n < tty_cols) tty->cursor_x += (uint32_t)n; else tty->cursor_x = tty_cols - 1;
                        } else {
                            if ((int)tty->cursor_x >= n) tty->cursor_x -= n; else tty->cursor_x = 0;
                        }
                        tty->need_wrap = 0;
                        if (tty_on_vga) console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (!tty->ansi_csi_private && final_byte == 'r') {
                        uint32_t rows = devfs_tty_rows();
                        if (rows == 0) rows = 1;
                        if (tty->ansi_param_count == 0) {
                            devfs_tty_init_scroll(tty);
                        } else {
                            int top = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                          ? tty->ansi_param[0] : 1;
                            int bot = (tty->ansi_param_count > 1 && tty->ansi_param[1] > 0)
                                          ? tty->ansi_param[1]
                                          : (int)rows;
                            if ((uint32_t)top > rows) top = (int)rows;
                            if ((uint32_t)bot > rows) bot = (int)rows;
                            if (top < bot) {
                                tty->scroll_top = (uint32_t)top - 1u;
                                tty->scroll_bottom = (uint32_t)bot - 1u;
                            }
                        }
                        tty->cursor_x = 0;
                        tty->cursor_y = 0;
                        tty->need_wrap = 0;
                        if (tty_on_vga)
                            console_set_cursor(0, 0);
                        if (tty_on_vga && cirrusfb_is_ready())
                            cirrusfb_set_margin_rows(tty->scroll_top);
                    } else if (!tty->ansi_csi_private && final_byte == 'L') {
                        int n = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                    ? tty->ansi_param[0] : 1;
                        uint32_t cols = devfs_tty_cols();
                        uint32_t y0 = tty->cursor_y;
                        uint32_t bot = tty->scroll_bottom;
                        for (int ins = 0; ins < n; ins++) {
                            if (y0 < bot)
                                devfs_tty_scroll_backing_down(tty, y0, bot);
                        }
                        if (tty_on_vga) {
                            for (uint32_t y = y0; y <= bot; y++)
                                devfs_tty_blit_cells(tty, 0,
                                    cols > 0 ? cols - 1 : 0, y);
                        }
                        tty->need_wrap = 0;
                    } else if (!tty->ansi_csi_private && final_byte == 'M') {
                        int n = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                    ? tty->ansi_param[0] : 1;
                        uint32_t cols = devfs_tty_cols();
                        uint32_t rows = devfs_tty_rows();
                        uint32_t bot = tty->scroll_bottom;
                        if (bot >= rows) bot = rows - 1;
                        for (int del = 0; del < n; del++) {
                            if (tty->cursor_y >= rows) break;
                            for (uint32_t y = tty->cursor_y; y < bot && y + 1 < rows; y++) {
                                for (uint32_t x = 0; x < cols; x++) {
                                    size_t base = ((size_t)y) * cols * 4u;
                                    if (tty->screen) {
                                        memcpy(tty->screen + base + (size_t)x * 4u,
                                               tty->screen + base + (size_t)cols * 4u + (size_t)x * 4u, 4u);
                                    }
                                }
                            }
                            if (tty->screen && cols > 0) {
                                for (uint32_t x = 0; x < cols; x++) {
                                    tty_cell_store(tty->screen, bot * cols + x, (uint16_t)' ', tty->current_attr);
                                }
                            }
                            if (tty_on_vga) {
                                for (uint32_t y = tty->cursor_y; y <= bot; y++)
                                    devfs_tty_blit_cells(tty, 0, cols > 0 ? cols - 1 : 0, y);
                            }
                        }
                        tty->need_wrap = 0;
                    } else if (!tty->ansi_csi_private && final_byte == '@') {
                        /* ICH: insert n blank cells at cursor (ncurses ich/ich1). */
                        int n = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                    ? tty->ansi_param[0] : 1;
                        devfs_tty_insert_cells(tty, tty_on_vga, tty->cursor_x, tty->cursor_y, n);
                        tty->need_wrap = 0;
                        if (tty_on_vga)
                            console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (!tty->ansi_csi_private && final_byte == 'P') {
                        /* DCH: delete n cells at cursor (ncurses dch/dch1). */
                        int n = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                    ? tty->ansi_param[0] : 1;
                        devfs_tty_delete_cells(tty, tty_on_vga, tty->cursor_x, tty->cursor_y, n);
                        tty->need_wrap = 0;
                        if (tty_on_vga)
                            console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (!tty->ansi_csi_private && final_byte == 'X') {
                        /* ECH: erase n cells at cursor without moving it (ncurses ech).
                         * Without this, htop CPU meters smear leftover bar glyphs. */
                        int n = (tty->ansi_param_count > 0 && tty->ansi_param[0] > 0)
                                    ? tty->ansi_param[0] : 1;
                        uint32_t saved_x = tty->cursor_x;
                        uint32_t saved_y = tty->cursor_y;
                        devfs_tty_erase_cells(tty, tty_on_vga, saved_x, saved_y, n);
                        tty->cursor_x = saved_x;
                        tty->cursor_y = saved_y;
                        tty->need_wrap = 0;
                        if (tty_on_vga)
                            console_set_cursor(tty->cursor_x, tty->cursor_y);
                    } else if (final_byte == 'h' || final_byte == 'l') {
                        int set = (final_byte == 'h');
                        if (tty->ansi_csi_private) {
                            for (int pi = 0; pi < tty->ansi_param_count; pi++) {
                                int mode = tty->ansi_param[pi];
                                if (mode == 1049 || mode == 47) {
                                    /* smcup/rmcup: alternate screen (nano/htop/ncurses) */
                                    if (set) {
                                        size_t scr_sz = devfs_tty_screen_bytes();
                                        if (!tty->alt_active) {
                                            if (!tty->alt_screen)
                                                tty->alt_screen = (uint8_t *)kmalloc(scr_sz);
                                            if (tty->alt_screen && tty->screen)
                                                memcpy(tty->alt_screen, tty->screen, scr_sz);
                                            tty->alt_active = 1;
                                        }
                                        tty->saved_x = tty->cursor_x;
                                        tty->saved_y = tty->cursor_y;
                                        devfs_tty_clear_backing_fast(tty, tty->current_attr);
                                        tty->cursor_x = 0;
                                        tty->cursor_y = 0;
                                        if (tty_on_vga) {
                                            console_clear_screen_attr(tty->current_attr);
                                            console_set_cursor(0, 0);
                                        }
                                    } else {
                                        devfs_tty_leave_alt_screen_locked(tty);
                                    }
                                }
                            }
                        } else {
                            /* SM/RM: CSI 4h / 4l = IRM insert mode (terminfo smir/rmir). */
                            for (int pi = 0; pi < tty->ansi_param_count; pi++) {
                                if (tty->ansi_param[pi] == 4)
                                    tty->insert_mode = set ? 1 : 0;
                            }
                        }
                    }
                    devfs_tty_vt_reset(tty);
                } else {
                    /* Invalid byte: cancel instead of swallowing future text. */
                    devfs_tty_vt_reset(tty);
                }
            }
        }
    }
    if (tty_on_vga_batch) {
        console_set_cursor(t->cursor_x, t->cursor_y);
        console_end_tty_batch();
    }
    release_irqrestore(&t->out_lock, out_flags);
    /* Also append written chars to stdout/stderr ring buffers if applicable */
    if (path) {
        int which = -1;
        if (strcmp(path, "/dev/stdout") == 0) which = 0;
        else if (strcmp(path, "/dev/stderr") == 0) which = 1;
        if (which >= 0) {
            stdio_ring_t *rb = &stdio_bufs[which];
            unsigned long flags = 0;
            acquire_irqsave(&rb->lock, &flags);
            for (size_t ii = 0; ii < size; ii++) {
                char ch2 = s[ii];
                size_t next = (rb->tail + 1) % rb->cap;
                if (next != rb->head) {
                    rb->buf[rb->tail] = ch2;
                    rb->tail = next;
                } else {
                    /* buffer full: drop oldest */
                    rb->head = (rb->head + 1) % rb->cap;
                    rb->buf[rb->tail] = ch2;
                    rb->tail = (rb->tail + 1) % rb->cap;
                }
            }
            /* wake readers */
            for (int wi = 0; wi < rb->waiters_count; wi++) {
                int tid = rb->waiters[wi];
                if (tid >= 0) thread_unblock(tid);
            }
            rb->waiters_count = 0;
            release_irqrestore(&rb->lock, flags);
        }
    }
    return (ssize_t)size;
}

static void devfs_release(struct fs_file *file) {
    if (!file) return;
    if (evdev_is_file(file))
        evdev_release(file);
    if (pty_is_file(file)) {
        pty_release_handle(file);
        if (file->path) kfree((void *)file->path);
        kfree(file);
        return;
    }
    // free driver_private if it was allocated for special device markers
    if (file->driver_private) {
        uintptr_t dp = (uintptr_t)file->driver_private;
        uintptr_t base_tty = (uintptr_t)&dev_ttys[0];
        uintptr_t end_tty = (uintptr_t)&dev_ttys[DEVFS_TTY_COUNT];
        uintptr_t base_blk = (uintptr_t)&dev_blocks[0];
        uintptr_t end_blk = (uintptr_t)&dev_blocks[dev_block_count];
        int is_allocated_marker = 1;
        /* if driver_private points into tty array or block array, don't free */
        if (dp >= base_tty && dp < end_tty) is_allocated_marker = 0;
        if (dp >= base_blk && dp < end_blk) is_allocated_marker = 0;
        /* if driver_private matches any registered dev_chars entry, do not free (it's owned by caller) */
        for (int ci = 0; ci < __atomic_load_n(&dev_char_count, __ATOMIC_ACQUIRE); ci++) {
            if (file->driver_private == __atomic_load_n(&dev_chars[ci].driver_private, __ATOMIC_ACQUIRE)) { is_allocated_marker = 0; break; }
        }
        if (is_allocated_marker) {
            kfree(file->driver_private);
        }
    }
    if (file->path) kfree((void*)file->path);
    kfree(file);
}

int devfs_block_count(void) {
    return dev_block_count;
}

int devfs_block_get(int index, char *out_name, size_t out_cap, int *out_device_id, uint32_t *out_sectors) {
    if (index < 0 || index >= dev_block_count) return -1;
    if (!out_name || out_cap == 0) return -1;
    const char *path = dev_blocks[index].path;
    const char *last = path ? strrchr(path, '/') : NULL;
    const char *nm = last ? (last + 1) : (path ? path : "");
    strncpy(out_name, nm, out_cap - 1);
    out_name[out_cap - 1] = '\0';
    if (out_device_id) *out_device_id = dev_blocks[index].device_id;
    if (out_sectors) *out_sectors = dev_blocks[index].sectors;
    return 0;
}

int devfs_fill_stat(struct fs_file *file, struct stat *st) {
    if (!file || !st) return -1;
    if (pty_is_file(file))
        return pty_fill_stat(file, st);
    memset(st, 0, sizeof(*st));

    const char *p = file->path ? file->path : "";
#if defined(AUTOFS_CONTROL_DEVICE) && AUTOFS_CONTROL_DEVICE
    if (devfs_is_autofs_control(file)) {
        st->st_ino = 2235;
        st->st_mode = (mode_t)(S_IFCHR | 0600);
        st->st_nlink = 1;
        st->st_rdev = MKDEV(10, 235);
        return 0;
    }
#endif
    /* directory /dev */
    if (strcmp(p, "/dev") == 0 || strcmp(p, "/dev/") == 0 || file->type == FS_TYPE_DIR) {
        st->st_ino = 2;
        st->st_mode = (mode_t)(S_IFDIR | 0755);
        st->st_nlink = 2;
        st->st_uid = 0;
        st->st_gid = 0;
        st->st_size = 0;
        return 0;
    }

    /* block device node? */
    int did = devfs_get_device_id(p);
    if (did >= 0) {
        st->st_ino = (ino_t)(1000u + (unsigned)did);
        st->st_mode = (mode_t)(S_IFBLK | 0600);
        st->st_nlink = 1;
        st->st_uid = 0;
        st->st_gid = 0;
        st->st_size = (off_t)file->size;
        /* Linux majors: 8=sd, 11=sr, 259=nvme (simplified). */
        {
            const char *nm = strrchr(p, '/');
            nm = nm ? nm + 1 : p;
            unsigned major = 0, minor = 0;
            if (nm[0] == 's' && nm[1] == 'd' && nm[2] >= 'a' && nm[2] <= 'z') {
                int disk = nm[2] - 'a';
                int part = 0;
                if (nm[3] >= '1' && nm[3] <= '9')
                    part = nm[3] - '0';
                major = DISK_MAJOR_SD;
                minor = (unsigned)(disk * 16 + part);
            } else if ((nm[0] == 's' && nm[1] == 'r' && nm[2] >= '0' && nm[2] <= '9') ||
                       strcmp(nm, "cdrom") == 0) {
                major = DISK_MAJOR_SR;
                if (strcmp(nm, "cdrom") == 0)
                    minor = 0;
                else {
                    for (int k = 2; nm[k] >= '0' && nm[k] <= '9'; k++)
                        minor = minor * 10u + (unsigned)(nm[k] - '0');
                }
            } else if (strncmp(nm, "nvme", 4) == 0) {
                major = 259;
                minor = (unsigned)did;
            } else {
                major = DISK_MAJOR_SD;
                minor = (unsigned)did * 16u;
            }
            st->st_rdev = MKDEV(major, minor);
        }
        return 0;
    }

    /* /dev/fb0: Linux fb major 29, minor 0 */
    if (strcmp(p, "/dev/fb0") == 0) {
        st->st_dev = MKDEV(0, 1); /* arbitrary containing device */
        st->st_ino = 2100;
        st->st_mode = (mode_t)(S_IFCHR | 0666);
        st->st_nlink = 1;
        st->st_uid = 0;
        st->st_gid = 0;
        st->st_rdev = MKDEV(FB_MAJOR, 0);
        st->st_size = (off_t)fbdev_byte_len();
        return 0;
    }

    /* Linux INPUT_MAJOR 13: mice=63, eventN=64+N (drivers/input/input.c). */
    if (strcmp(p, "/dev/input/mice") == 0) {
        st->st_ino = 2202;
        st->st_mode = (mode_t)(S_IFCHR | 0666);
        st->st_nlink = 1;
        st->st_rdev = MKDEV(INPUT_MAJOR, 63);
        return 0;
    }
    if (strcmp(p, "/dev/input/event0") == 0) {
        st->st_ino = 2200;
        st->st_mode = (mode_t)(S_IFCHR | 0666);
        st->st_nlink = 1;
        st->st_rdev = MKDEV(INPUT_MAJOR, 64);
        return 0;
    }
    if (strcmp(p, "/dev/input/event1") == 0) {
        st->st_ino = 2201;
        st->st_mode = (mode_t)(S_IFCHR | 0666);
        st->st_nlink = 1;
        st->st_rdev = MKDEV(INPUT_MAJOR, 65);
        return 0;
    }

    /* tty and special devices behave like character devices */
    st->st_ino = 2000;
    st->st_mode = (mode_t)(S_IFCHR | 0666);
    st->st_nlink = 1;
    st->st_uid = 0;
    st->st_gid = 0;
    st->st_size = 0;
    int tty = devfs_path_to_tty(p);
    if (tty >= 0 && tty < DEVFS_TTY_COUNT) {
        st->st_mode = (mode_t)(S_IFCHR | dev_ttys[tty].node_mode);
        st->st_uid = dev_ttys[tty].node_uid;
        st->st_gid = dev_ttys[tty].node_gid;
    }
    /* Linux: /dev/ttyN = char 4:N, /dev/console = char 5:1, /dev/tty = 5:0.
       Xorg's xf86HasTTYs() requires major(st_rdev)==TTY_MAJOR (4) for /dev/tty0. */
    if (strcmp(p, "/dev/console") == 0) {
        st->st_rdev = MKDEV(5, 1);
    } else {
        int ttyi = devfs_path_to_tty(p);
        if (ttyi >= 0 && ttyi < DEVFS_TTY_COUNT) {
            int minor = ttyi + 1;
            if (!strcmp(p, "/dev/tty0") || !strcmp(p, "/dev/vc/0")) minor = 0;
            else if (!strncmp(p, "/dev/ttyS", 9)) minor = ttyi;
            st->st_rdev = MKDEV(4, (unsigned)minor);
        }
    }
    /* Special device nodes need Linux rdev numbers. glibc daemon() validates
     * /dev/null via fstat: st_mode S_IFCHR and st_rdev == makedev(1,3), else
     * it returns -1/ENODEV ("No such device: daemon failed" from tmux). */
    if (strcmp(p, "/dev/null") == 0)
        st->st_rdev = MKDEV(1, 3);
    else if (strcmp(p, "/dev/zero") == 0)
        st->st_rdev = MKDEV(1, 5);
    else if (strcmp(p, "/dev/full") == 0)
        st->st_rdev = MKDEV(1, 7);
    else if (strcmp(p, "/dev/random") == 0)
        st->st_rdev = MKDEV(1, 8);
    else if (strcmp(p, "/dev/urandom") == 0)
        st->st_rdev = MKDEV(1, 9);
    else if (strcmp(p, "/dev/kmsg") == 0)
        st->st_rdev = MKDEV(1, 11);
    else if (strcmp(p, "/dev/tty") == 0)
        st->st_rdev = MKDEV(5, 0);
    else if (strcmp(p, "/dev/ptmx") == 0)
        st->st_rdev = MKDEV(5, 2);
    return 0;
}

int devfs_register(void) {
    /* init ttys */
    for (int i = 0; i < DEVFS_TTY_COUNT; i++) {
        dev_ttys[i].id = i;
        dev_ttys[i].node_mode = 0620;
        dev_ttys[i].node_uid = 0;
        dev_ttys[i].node_gid = 5; /* tty */
        dev_ttys[i].cursor_x = get_cursor_x();
        dev_ttys[i].cursor_y = get_cursor_y();
        devfs_tty_init_scroll(&dev_ttys[i]);
        dev_ttys[i].in_head = dev_ttys[i].in_tail = dev_ttys[i].in_count = 0;
        dev_ttys[i].in_lock.lock = 0;
        dev_ttys[i].out_lock.lock = 0;
        dev_ttys[i].waiters_count = 0;
        dev_ttys[i].fg_pgrp = -1;
        size_t scr_sz = devfs_tty_screen_bytes();
        dev_ttys[i].screen = (uint8_t*)kmalloc(scr_sz);
        if (dev_ttys[i].screen) {
            uint32_t n = devfs_tty_rows() * devfs_tty_cols();
            for (uint32_t j = 0; j < n; j++)
                tty_cell_store(dev_ttys[i].screen, j, (uint16_t)' ', GRAY_ON_BLACK);
        }
        /* initialize ANSI/escape parsing state and current attribute */
        dev_ttys[i].current_attr = GRAY_ON_BLACK;
        dev_ttys[i].ansi_escape_state = 0;
        dev_ttys[i].g0_is_acs = 0;
        dev_ttys[i].acs_mode = 0;
        dev_ttys[i].insert_mode = 0;
        dev_ttys[i].ansi_csi_private = 0;
        dev_ttys[i].ansi_param_count = 0;
        dev_ttys[i].ansi_current_param = 0;
        dev_ttys[i].controlling_sid = -1;
        dev_ttys[i].term_iflag = TTY_IFLAG_SANE;
        dev_ttys[i].term_oflag = TTY_OFLAG_SANE;
        dev_ttys[i].term_cflag = TTY_CFLAG_SANE;
        dev_ttys[i].term_lflag = TTY_LFLAG_SANE;
        dev_ttys[i].term_vmin = 1;
        dev_ttys[i].term_vtime = 0;
        dev_ttys[i].echo_escape_state = 0;
        dev_ttys[i].unget_char = -1;
        dev_ttys[i].irq_ovf_head = 0;
        dev_ttys[i].irq_ovf_tail = 0;
        dev_ttys[i].irq_ovf_count = 0;
        dev_ttys[i].irq_ovf_lock.lock = 0;
    }
    /* Capture boot-time console into tty0 so VC switch can restore it. */
    devfs_tty_snapshot_visible(&dev_ttys[0]);
    /* init stdio ring buffers */
    for (int si = 0; si < 2; si++) {
        stdio_bufs[si].cap = 4096;
        stdio_bufs[si].buf = (char*)kmalloc(stdio_bufs[si].cap);
        stdio_bufs[si].head = stdio_bufs[si].tail = 0;
        stdio_bufs[si].lock.lock = 0;
        stdio_bufs[si].waiters_count = 0;
    }
    devfs_entropy = 0;
    devfs_random_waiters_count = 0;
    devfs_ops.name = "devfs";
    devfs_ops.create = devfs_create;
    devfs_ops.open = devfs_open;
    devfs_ops.read = devfs_read;
    devfs_ops.write = devfs_write;
    devfs_ops.chmod = devfs_chmod;
    devfs_ops.unlink = devfs_unlink;
    devfs_ops.release = devfs_release;
    devfs_driver.ops = &devfs_ops;
    /* set a unique non-NULL driver_data so VFS dispatch finds this driver for our files */
    devfs_driver_data = &devfs_driver; /* unique pointer */
    devfs_driver.driver_data = &devfs_driver_data;
    int r = fs_register_driver(&devfs_driver);
    if (r == 0) {
        devfs_ready = 1;
        if (!thread_create(vt_worker, "vt-worker"))
            klogprintf("devfs: unable to start VT worker\n");
    }
    return r;
}

void devfs_tty_realloc_for_console(void) {
    size_t scr_sz = devfs_tty_screen_bytes();
    uint8_t *new_screens[DEVFS_TTY_COUNT];
    int i;
    for (i = 0; i < DEVFS_TTY_COUNT; i++)
        new_screens[i] = NULL;
    for (i = 0; i < DEVFS_TTY_COUNT; i++) {
        new_screens[i] = (uint8_t*)kmalloc(scr_sz);
        if (!new_screens[i]) {
            for (int j = 0; j < i; j++) {
                kfree(new_screens[j]);
                new_screens[j] = NULL;
            }
            return;
        }
    }
    for (i = 0; i < DEVFS_TTY_COUNT; i++) {
        if (dev_ttys[i].alt_screen) {
            kfree(dev_ttys[i].alt_screen);
            dev_ttys[i].alt_screen = NULL;
            dev_ttys[i].alt_active = 0;
        }
        kfree(dev_ttys[i].screen);
        dev_ttys[i].screen = new_screens[i];
        uint32_t n = devfs_tty_rows() * devfs_tty_cols();
        for (uint32_t j = 0; j < n; j++)
            tty_cell_store(dev_ttys[i].screen, j, (uint16_t)' ', GRAY_ON_BLACK);
        dev_ttys[i].cursor_x = 0;
        dev_ttys[i].cursor_y = 0;
        devfs_tty_init_scroll(&dev_ttys[i]);
        dev_ttys[i].ansi_escape_state = 0;
        dev_ttys[i].ansi_csi_private = 0;
        dev_ttys[i].ansi_param_count = 0;
        dev_ttys[i].ansi_current_param = 0;
        dev_ttys[i].g0_is_acs = 0;
        dev_ttys[i].acs_mode = 0;
        dev_ttys[i].insert_mode = 0;
        dev_ttys[i].echo_escape_state = 0;
    }
}

int devfs_mount(const char *path) {
    if (!path) return -1;
    return fs_mount(path, &devfs_driver);
}

void devfs_tty_switch_debug_mark(const char *message) {
    if (!devfs_tty_switch_debug_active || !message) return;
    int cols = console_max_cols();
    int rows = console_max_rows();
    if (cols <= 0 || rows <= 4) return;
    if (cols > 120) cols = 120;
    console_fill_rect(0, 4, (uint32_t)cols, 1, ' ', 0x1Fu);
    console_write_str_xy(0, 4, message, 0x1Fu);
}

void devfs_tty_switch_debug_begin(void) {
    /* Disabled after locating the VT path: painting here perturbs handoff. */
    devfs_tty_switch_debug_active = 0;
}

void devfs_tty_switch_debug_end(void) {
    devfs_tty_switch_debug_mark("VT_ACTIVATE: switch returned");
    devfs_tty_switch_debug_active = 0;
}

int devfs_switch_tty(int index) {
    devfs_tty_switch_debug_mark("VT switch: entered");
    if (index < 0 || index >= DEVFS_TTY_COUNT) return -1;
    if (index == devfs_active) {
        devfs_tty_switch_debug_mark("VT switch: already active");
        return 0;
    }

    /* Serialize against the painter for the destination tty (write_stream /
     * echo hold out_lock). ISR-callable: never spin here, defer the switch
     * if the destination is being painted right now (T6). */
    struct devfs_tty *dst = &dev_ttys[index];
    if (!try_acquire(&dst->out_lock)) {
        devfs_tty_switch_debug_mark("VT switch: destination busy");
        return -1;
    }
    devfs_tty_switch_debug_mark("VT switch: destination locked");
    if (index == devfs_active) {
        release(&dst->out_lock);
        devfs_tty_switch_debug_mark("VT switch: already active after lock");
        return 0;
    }

    /* When cirrusfb is active, tty backing store matches its internal textbuf.
       Never memcpy fbcon-sized buffers into legacy VGA text memory; that corrupts memory. */
    if (cirrusfb_is_ready()) {
        if (!video_kd_graphics()) devfs_tty_snapshot_visible(&dev_ttys[devfs_active]);
        devfs_tty_switch_debug_mark("VT switch: source snapshot done");
        devfs_active = index;
        devfs_tty_switch_debug_mark("VT switch: repaint begin");
        devfs_tty_blit_to_console(dst);
        devfs_tty_switch_debug_mark("VT switch: repaint returned");
        release(&dst->out_lock);
        return 0;
    }

    if (vbe_is_available()) {
        if (!video_kd_graphics()) devfs_tty_snapshot_visible(&dev_ttys[devfs_active]);
        devfs_tty_switch_debug_mark("VT switch: source snapshot done");
        devfs_active = index;
        devfs_tty_switch_debug_mark("VT switch: repaint begin");
        devfs_tty_blit_to_console(dst);
        devfs_tty_switch_debug_mark("VT switch: repaint returned");
        release(&dst->out_lock);
        return 0;
    }

    /* Fallback: legacy VGA text mode only.
       Clamp copy size so we never write beyond the actual VGA text buffer. */
    if (!video_kd_graphics()) devfs_tty_snapshot_visible(&dev_ttys[devfs_active]);
    devfs_tty_switch_debug_mark("VT switch: source snapshot done");
    devfs_active = index;
    devfs_tty_switch_debug_mark("VT switch: repaint begin");
    devfs_tty_blit_to_console(dst);
    devfs_tty_switch_debug_mark("VT switch: repaint returned");
    release(&dst->out_lock);
    /* set current user/process to first process attached to this tty, if any */
    /* NOTE:
       Do NOT call thread_set_current_user() here.
       current_user must track the *currently running* user thread (scheduler-owned),
       not "foreground tty process". Desync causes syscalls to be dispatched using the
       wrong thread struct and leads to user-mode GPF after vfork/exec. */
    return 0;
}

int devfs_tty_count(void) { return DEVFS_TTY_COUNT; }

int devfs_unregister(void) {
    for (int i = 0; i < DEVFS_TTY_COUNT; i++) {
        if (dev_ttys[i].alt_screen) kfree(dev_ttys[i].alt_screen);
        if (dev_ttys[i].screen) kfree(dev_ttys[i].screen);
    }
    devfs_ready = 0;
    return fs_unregister_driver(&devfs_driver);
}

int devfs_is_ready(void) { return devfs_ready; }

int devfs_register_autofs_control(void) {
#if defined(AUTOFS_CONTROL_DEVICE) && AUTOFS_CONTROL_DEVICE
    if (!devfs_ready) return -19;
    return devfs_create_char_node("/dev/autofs", &devfs_autofs_control_marker);
#else
    return -95;
#endif
}

static int devfs_tty_try_erase(struct devfs_tty *t, int tty) {
    if (!t || t->in_count <= 0) return 0;
    /* Do not erase past a newline (start of current line). */
    int last_idx = t->in_tail - 1;
    if (last_idx < 0) last_idx += (int)sizeof(t->inbuf);
    if (t->inbuf[last_idx] == '\n') return 0;
    /* Remove last buffered character. */
    t->in_tail = last_idx;
    t->in_count--;
    /* Echo erase: use TTY's cursor (kept in sync on each echo) so visual matches buffer.
     * The console/cursor/VRAM are owned by out_lock; take it best-effort like
     * devfs_tty_echo_bytes (drop the visual if another painter holds it). */
    if ((t->term_lflag & TTY_ECHO) /* ECHO */ && tty == devfs_get_active()) {
        if (t->cursor_x > 0) {
            if (try_acquire(&t->out_lock)) {
                uint32_t cx = (uint32_t)t->cursor_x;
                uint32_t cy = (uint32_t)t->cursor_y;
                int visible = !video_kd_graphics();
                uint8_t attr = visible ? console_get_cell_attr(cx - 1, cy) : t->current_attr;
                if (t->screen)
                    tty_cell_store(t->screen, cy * devfs_tty_cols() + cx - 1, ' ', attr);
                if (visible) console_putch_xy(cx - 1, cy, ' ', attr);
                t->cursor_x = cx - 1;
                if (visible) console_set_cursor(t->cursor_x, t->cursor_y);
                release(&t->out_lock);
            }
        }
    }
    return 1;
}

/* push input char into tty's input queue and wake waiters */
void devfs_tty_push_input(int tty, char c) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return;
    struct devfs_tty *t = &dev_ttys[tty];
    unsigned char uc = (unsigned char)c;
    unsigned long flags = 0;
    acquire_irqsave(&t->in_lock, &flags);
    if (tty_map_iflag(t, &uc)) {
        tty_drain_irq_ovf_locked(t);
        (void)tty_enqueue_byte_locked(t, uc);
        tty_wake_waiters_locked(t);
        release_irqrestore(&t->in_lock, flags);
        tty_echo_input_byte(t, uc);
        return;
    }
    release_irqrestore(&t->in_lock, flags);
}

int devfs_get_active(void) { return devfs_active; }

ssize_t devfs_tty_debug_dump(char *buf, size_t size) {
    if (!buf || size == 0) return 0;
    size_t w = 0;
    uint32_t cols = devfs_tty_cols();
    uint32_t rows = devfs_tty_rows();
    w += (size_t)snprintf(buf + w, (w < size) ? size - w : 0,
                          "active=%d cols=%u rows=%u\n", devfs_active + 1, cols, rows);
    for (int i = 0; i < DEVFS_TTY_COUNT; i++) {
        struct devfs_tty *t = &dev_ttys[i];
        size_t cells = (size_t)cols * (size_t)rows;
        size_t nonspace = 0;
        char preview[65];
        size_t pi = 0;
        if (t->screen) {
            for (size_t c = 0; c < cells; c++) {
                uint16_t g = tty_cell_glyph(t->screen, (uint32_t)c);
                uint8_t ch = (g < 256u) ? (uint8_t)g : (uint8_t)'?';
                if (ch != ' ' && ch != '\0') {
                    nonspace++;
                    if (pi + 1 < sizeof(preview)) {
                        preview[pi++] = (ch >= 32 && ch <= 126) ? (char)ch : '.';
                    }
                }
            }
        }
        preview[pi] = '\0';
        w += (size_t)snprintf(buf + w, (w < size) ? size - w : 0,
                              "tty%d cur=%u,%u attr=0x%02x fg=%d sid=%d nonspace=%llu preview=\"%s\"\n",
                              i + 1,
                              (unsigned)t->cursor_x,
                              (unsigned)t->cursor_y,
                              (unsigned)t->current_attr,
                              t->fg_pgrp,
                              t->controlling_sid,
                              (unsigned long long)nonspace,
                              preview);
        if (w >= size) return (ssize_t)size;
    }
    return (ssize_t)w;
}

volatile uint64_t g_diag_pushed = 0;
volatile uint64_t g_diag_dropped = 0;
volatile uint64_t g_diag_consumed = 0;

void devfs_tty_push_input_sequence(int tty, const char *seq, size_t len) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT || !seq || len == 0)
        return;
    struct devfs_tty *t = &dev_ttys[tty];
    if (len == 0)
        return;

    /*
     * A key string is one input event.  Linux's keyboard/tty flip-buffer path
     * cannot expose a suffix such as "[H" without the leading ESC.  Reserve
     * and enqueue the complete string while holding the tty input lock.
     */
    unsigned long flags = 0;
    if (!try_acquire(&t->in_lock)) {
        /*
         * The reader holds in_lock (it may even be blocked holding it).  An
         * ISR must NEVER spin on that lock — the reader can sleep waiting for
         * input, so the push would deadlock that CPU and stall the keyboard.
         * Park the whole sequence in irq_ovf instead; it is drained in order
         * before the next read.  Bytes are pushed under irq_ovf_lock so a
         * multi-byte key stays contiguous.
         */
        for (size_t i = 0; i < len; i++) {
            unsigned char uc = (unsigned char)seq[i];
            if (!tty_map_iflag(t, &uc))
                continue;
            if (tty_irq_ovf_push(t, uc))
                g_diag_pushed++;
            else
                g_diag_dropped++;
        }
        tty_wake_waiters_unlocked(t);
        thread_request_resched();
        return;
    }
    tty_drain_irq_ovf_locked(t);
    /*
     * Never drop a key event on a full inbuf: overflow spills into irq_ovf
     * below and is drained back into inbuf before the next read (in order),
     * so line editors keep a coherent ESC/key sequence instead of silently
     * losing arrow/Home presses while a wrapped line is being edited.
     */
    for (size_t i = 0; i < len; i++) {
        unsigned char uc = (unsigned char)seq[i];
        if (!tty_map_iflag(t, &uc))
            continue;
        tty_enqueue_byte_locked(t, uc);
    }
    tty_drain_irq_ovf_locked(t);
    tty_wake_waiters_locked(t);
    release_irqrestore(&t->in_lock, flags);
    thread_request_resched();
}

/* Keyboard ISR: never drop keys into unget_char (read() did not consume it).
 * If in_lock is held on another CPU, park the post-iflag byte in irq_ovf. */
void devfs_tty_push_input_noblock(int tty, char c) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return;
    struct devfs_tty *t = &dev_ttys[tty];
    unsigned char uc = (unsigned char)c;
    int isig = (t->term_lflag & TTY_ISIG) ? 1 : 0;

    if (!try_acquire(&t->in_lock)) {
        if (uc == 0x03 && isig) {
            int pgrp = devfs_get_tty_fg_pgrp(tty);
            if (pgrp >= 0)
                thread_send_sigint_to_pgrp(pgrp);
            thread_request_resched();
            return;
        }
        if (tty_map_iflag(t, &uc)) {
            if (tty_irq_ovf_push(t, uc))
                g_diag_pushed++;
            else
                g_diag_dropped++;
            tty_echo_input_byte(t, uc);
        }
        tty_wake_waiters_unlocked(t);
        thread_request_resched();
        return;
    }

    if (uc == 0x03 && isig) {
        if (t->fg_pgrp >= 0) thread_send_sigint_to_pgrp(t->fg_pgrp);
        tty_wake_waiters_locked(t);
        int do_echo_cc = (tty == devfs_get_active() && (t->term_lflag & TTY_ECHO));
        release(&t->in_lock);
        if (do_echo_cc) {
            static const uint8_t echo_intr[] = { '^', 'C', '\n' };
            devfs_tty_echo_bytes(t, echo_intr, sizeof(echo_intr));
        }
        thread_request_resched();
        return;
    }

    if (!tty_map_iflag(t, &uc)) {
        release(&t->in_lock);
        return;
    }
    tty_drain_irq_ovf_locked(t);
    (void)tty_enqueue_byte_locked(t, uc);
    tty_wake_waiters_locked(t);
    release(&t->in_lock);
    tty_echo_input_byte(t, uc);
    thread_request_resched();
}

int devfs_tty_pop_nb(int tty) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return -1;
    struct devfs_tty *t = &dev_ttys[tty];
    unsigned long flags = 0;
    acquire_irqsave(&t->in_lock, &flags);
    int c = tty_take_inbyte_locked(t);
    release_irqrestore(&t->in_lock, flags);
    return c;
}

int devfs_tty_unget(int tty, int c) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return -1;
    if (c < 0 || c > 255) return -1;
    struct devfs_tty *t = &dev_ttys[tty];
    unsigned long flags = 0;
    acquire_irqsave(&t->in_lock, &flags);
    if (t->unget_char >= 0) { release_irqrestore(&t->in_lock, flags); return -1; }
    t->unget_char = (unsigned char)c;
    release_irqrestore(&t->in_lock, flags);
    return 0;
}

int devfs_tty_available(int tty) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return 0;
    struct devfs_tty *t = &dev_ttys[tty];
    unsigned long flags = 0;
    acquire_irqsave(&t->in_lock, &flags);
    int v = tty_pending_locked(t);
    release_irqrestore(&t->in_lock, flags);
    return v;
}

void devfs_tty_flush_input(int tty) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT)
        return;
    struct devfs_tty *t = &dev_ttys[tty];
    unsigned long flags = 0;
    acquire_irqsave(&t->in_lock, &flags);
    t->in_head = 0;
    t->in_tail = 0;
    t->in_count = 0;
    t->unget_char = -1;
    t->echo_escape_state = 0;
    tty_irq_ovf_flush(t);
    release_irqrestore(&t->in_lock, flags);
}

int devfs_tty_add_waiter(int tty, int tid) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return -1;
    struct devfs_tty *t = &dev_ttys[tty];
    unsigned long flags = 0;
    acquire_irqsave(&t->in_lock, &flags);
    tty_drain_irq_ovf_locked(t);
    for (int i = 0; i < t->waiters_count; i++) if (t->waiters[i] == tid) {
        if (tty_pending_locked(t) > 0)
            thread_unblock(tid);
        release_irqrestore(&t->in_lock, flags);
        return 0;
    }
    if (t->waiters_count >= (int)(sizeof(t->waiters)/sizeof(t->waiters[0]))) { release_irqrestore(&t->in_lock, flags); return -1; }
    t->waiters[t->waiters_count++] = tid;
    /* Data may have arrived in irq_ovf after poll saw empty; do not sleep on it. */
    if (tty_pending_locked(t) > 0)
        thread_unblock(tid);
    release_irqrestore(&t->in_lock, flags);
    return 0;
}

void devfs_tty_remove_waiter(int tty, int tid) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return;
    struct devfs_tty *t = &dev_ttys[tty];
    unsigned long flags = 0;
    acquire_irqsave(&t->in_lock, &flags);
    for (int i = 0; i < t->waiters_count; i++) {
        if (t->waiters[i] == tid) {
            t->waiters[i] = t->waiters[t->waiters_count - 1];
            t->waiters_count--;
            break;
        }
    }
    release_irqrestore(&t->in_lock, flags);
}

void devfs_tty_remove_waiter_from_all_ttys(int tid) {
    if (tid < 0) return;
    for (int tty = 0; tty < DEVFS_TTY_COUNT; tty++) {
        for (;;) {
            struct devfs_tty *t = &dev_ttys[tty];
            unsigned long flags = 0;
            int found = 0;
            acquire_irqsave(&t->in_lock, &flags);
            for (int i = 0; i < t->waiters_count; i++) {
                if (t->waiters[i] == tid) {
                    t->waiters[i] = t->waiters[t->waiters_count - 1];
                    t->waiters_count--;
                    found = 1;
                    break;
                }
            }
            release_irqrestore(&t->in_lock, flags);
            if (!found) break;
        }
    }
}

/* Helpers exposed to other kernel components */
int devfs_tty_get_fg_pgrp(struct fs_file *file) {
    int idx = devfs_get_tty_index_from_file(file);
    if (idx < 0 || idx >= DEVFS_TTY_COUNT) return -1;
    return dev_ttys[idx].fg_pgrp;
}

int devfs_tty_set_fg_pgrp(struct fs_file *file, int pgrp) {
    int idx = devfs_get_tty_index_from_file(file);
    if (idx < 0 || idx >= DEVFS_TTY_COUNT) return -1;
    dev_ttys[idx].fg_pgrp = pgrp;
    return 0;
}

/* Get/set controlling session id via file handle helpers */
int devfs_get_tty_controlling_sid(struct fs_file *file) {
    if (!file || !file->driver_private) return -1;
    uintptr_t p = (uintptr_t)file->driver_private;
    uintptr_t base = (uintptr_t)&dev_ttys[0];
    uintptr_t end = (uintptr_t)&dev_ttys[DEVFS_TTY_COUNT];
    if (!(p >= base && p < end)) return -1;
    struct devfs_tty *t = (struct devfs_tty*)p;
    return t->controlling_sid;
}

int devfs_set_tty_controlling_sid(struct fs_file *file, int sid) {
    if (!file || !file->driver_private) return -1;
    uintptr_t p = (uintptr_t)file->driver_private;
    uintptr_t base = (uintptr_t)&dev_ttys[0];
    uintptr_t end = (uintptr_t)&dev_ttys[DEVFS_TTY_COUNT];
    if (!(p >= base && p < end)) return -1;
    struct devfs_tty *t = (struct devfs_tty*)p;
    t->controlling_sid = sid;
    return 0;
}

int devfs_tty_get_index_from_file(struct fs_file *file) {
    if (!file || !file->driver_private) return -1;
    uintptr_t p = (uintptr_t)file->driver_private;
    uintptr_t base = (uintptr_t)&dev_ttys[0];
    uintptr_t end = (uintptr_t)&dev_ttys[DEVFS_TTY_COUNT];
    if (!(p >= base && p < end)) return -1;
    struct devfs_tty *t = (struct devfs_tty*)p;
    return t->id;
}

int devfs_tty_attach_thread(struct fs_file *file, thread_t *th) {
    if (!file || !file->driver_private || !th) return -1;
    uintptr_t p = (uintptr_t)file->driver_private;
    uintptr_t base = (uintptr_t)&dev_ttys[0];
    uintptr_t end = (uintptr_t)&dev_ttys[DEVFS_TTY_COUNT];
    if (!(p >= base && p < end)) return -1;
    struct devfs_tty *t = (struct devfs_tty*)p;
    th->attached_tty = t->id;
    th->attached_pty = -1;
    return 0;
}

int devfs_is_tty_file(struct fs_file *file) {
    if (!file) return 0;
    if (pty_is_file(file)) return 1;
    /* Fast path by path name: treat console/stdin/stdout/stderr/tty as tty-like. */
    if (file->path) {
        if (strcmp(file->path, "/dev/console") == 0) return 1;
        if (strcmp(file->path, "/dev/tty") == 0) return 1;
        if (strcmp(file->path, "/dev/stdin") == 0) return 1;
        if (strcmp(file->path, "/dev/stdout") == 0) return 1;
        if (strcmp(file->path, "/dev/stderr") == 0) return 1;
    }
    /* driver_private for devfs files points into dev_ttys array */
    for (int i = 0; i < DEVFS_TTY_COUNT; i++) {
        if (file->driver_private == &dev_ttys[i]) return 1;
    }
    return 0;
}

/* Map an open file handle to a tty index if possible, or -1 otherwise.
+   Encapsulates logic used to resolve /dev/stdin/out/err, /dev/tty and ttyN. */
int devfs_get_tty_index_from_file(struct fs_file *file) {
    if (!file) return -1;
    if (file->path && (!strcmp(file->path, "/dev/tty0") ||
                       !strcmp(file->path, "/dev/vc/0")))
        return devfs_get_active();
    if (file->driver_private) {
        uintptr_t dp = (uintptr_t)file->driver_private;
        uintptr_t base_tty = (uintptr_t)&dev_ttys[0];
        uintptr_t end_tty = (uintptr_t)&dev_ttys[DEVFS_TTY_COUNT];
        if (dp >= base_tty && dp < end_tty) {
            struct devfs_tty *t = (struct devfs_tty*)dp;
            return t->id;
        }
        /* marker pointer for special devices */
        int marker = *(int*)file->driver_private;
        if ((marker & 0x80000000) == 0x80000000) {
            int si = marker & 0x7FFFFFFF;
            if (si == 3 || si == 6 || si == 4 || si == 5) {
                thread_t *cur = thread_current();
                return (cur && cur->attached_tty >= 0) ? cur->attached_tty : devfs_get_active();
            }
        }
    }
    if (file->path) {
        int path_tty = devfs_path_to_tty(file->path);
        if (path_tty >= 0) return path_tty;
        if (strcmp(file->path, "/dev/console") == 0) return 0;
        if (strcmp(file->path, "/dev/stdin") == 0 || strcmp(file->path, "/dev/tty") == 0) {
            thread_t *cur = thread_current();
            return (cur && cur->attached_tty >= 0) ? cur->attached_tty : devfs_get_active();
        }
    }
    return -1;
}

/* Return pointer to internal tty struct by index, or NULL if invalid. */
struct devfs_tty *devfs_get_tty_by_index(int idx) {
    if (idx < 0 || idx >= DEVFS_TTY_COUNT) return NULL;
    return &dev_ttys[idx];
}

int devfs_get_tty_fg_pgrp(int tty) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return -1;
    return dev_ttys[tty].fg_pgrp;
}

void devfs_set_tty_fg_pgrp(int tty, int pgrp) {
    if (tty < 0 || tty >= DEVFS_TTY_COUNT) return;
    dev_ttys[tty].fg_pgrp = pgrp;
}

/* Clear controlling_sid for any ttys owned by given session id */
void devfs_clear_controlling_by_sid(int sid) {
    for (int i = 0; i < DEVFS_TTY_COUNT; i++) {
        if (dev_ttys[i].controlling_sid == sid) dev_ttys[i].controlling_sid = -1;
    }
}

int devfs_create_block_node_lba(const char *path, int device_id, uint32_t start_lba, uint32_t sectors) {
    int slot = -1;
    if (!path) return -1;
    for (int i = 0; i < dev_block_count; i++) {
        if (dev_blocks[i].path[0] == 0) {
            if (slot < 0) slot = i;
            continue;
        }
        if (strcmp(dev_blocks[i].path, path) == 0) {
            dev_blocks[i].device_id = device_id;
            dev_blocks[i].start_lba = start_lba;
            dev_blocks[i].sectors = sectors;
            return 0;
        }
    }
    if (slot < 0) {
        if (dev_block_count >= (int)(sizeof(dev_blocks)/sizeof(dev_blocks[0]))) return -1;
        slot = dev_block_count++;
    }
    strncpy(dev_blocks[slot].path, path, sizeof(dev_blocks[slot].path)-1);
    dev_blocks[slot].path[sizeof(dev_blocks[slot].path)-1] = '\0';
    dev_blocks[slot].device_id = device_id;
    dev_blocks[slot].start_lba = start_lba;
    dev_blocks[slot].sectors = sectors;
    return 0;
}

int devfs_remove_block_node(const char *path) {
    int idx;
    if (!path) return -1;
    idx = devfs_find_block_by_path(path);
    if (idx < 0) return -1;
    /* Keep the slot address stable for open fds; I/O sees sectors==0. */
    dev_blocks[idx].path[0] = '\0';
    dev_blocks[idx].device_id = -1;
    dev_blocks[idx].start_lba = 0;
    dev_blocks[idx].sectors = 0;
    return 0;
}

int devfs_get_block_geom(const char *path, int *device_id, uint32_t *start_lba,
                         uint32_t *sectors) {
    int idx = devfs_find_block_by_path(path);
    if (idx < 0) return -1;
    if (device_id) *device_id = dev_blocks[idx].device_id;
    if (start_lba) *start_lba = dev_blocks[idx].start_lba;
    if (sectors) *sectors = dev_blocks[idx].sectors;
    return 0;
}

int devfs_get_logical_block_size(const char *path) {
    const char *base;
    if (!path) return 512;
    base = path;
    if (strncmp(path, "/dev/", 5) == 0)
        base = path + 5;
    if (strcmp(base, "cdrom") == 0 || (base[0] == 's' && base[1] == 'r'))
        return 2048;
    return 512;
}

int devfs_whole_disk_path(int device_id, char *out, size_t outlen) {
    int i, best = -1;
    if (!out || outlen == 0 || device_id < 0) return -1;
    for (i = 0; i < dev_block_count; i++) {
        const char *p = dev_blocks[i].path;
        const char *base;
        size_t n;
        int is_part = 0;
        if (!p[0] || dev_blocks[i].device_id != device_id)
            continue;
        if (dev_blocks[i].start_lba != 0)
            continue;
        if (strcmp(p, "/dev/cdrom") == 0)
            continue;
        base = (strncmp(p, "/dev/", 5) == 0) ? p + 5 : p;
        n = strlen(base);
        if (n >= 2 && base[0] == 's' && base[1] == 'd') {
            /* sda1 is a partition even at start_lba==0 (empty/misparsed). */
            if (n > 3 && base[3] >= '1' && base[3] <= '9')
                is_part = 1;
        } else if (strncmp(base, "nvme", 4) == 0) {
            const char *pp = strrchr(base, 'p');
            if (pp && pp[1] >= '1' && pp[1] <= '9')
                is_part = 1;
        }
        if (is_part)
            continue;
        best = i;
        if (strncmp(base, "sd", 2) == 0 || strncmp(base, "nvme", 4) == 0 ||
            strncmp(base, "sr", 2) == 0)
            break;
    }
    if (best < 0) return -1;
    strncpy(out, dev_blocks[best].path, outlen - 1);
    out[outlen - 1] = '\0';
    return 0;
}

void devfs_remove_partitions_of(const char *whole_path) {
    size_t wlen;
    const char *base;
    int nvme;
    if (!whole_path || whole_path[0] == 0) return;
    wlen = strlen(whole_path);
    base = (strncmp(whole_path, "/dev/", 5) == 0) ? whole_path + 5 : whole_path;
    nvme = (strncmp(base, "nvme", 4) == 0);
    for (int i = 0; i < dev_block_count; i++) {
        const char *p = dev_blocks[i].path;
        if (!p[0] || strcmp(p, whole_path) == 0)
            continue;
        if (strncmp(p, whole_path, wlen) != 0)
            continue;
        if (nvme) {
            if (p[wlen] == 'p' && p[wlen + 1] >= '1' && p[wlen + 1] <= '9')
                (void)devfs_remove_block_node(p);
        } else if (p[wlen] >= '1' && p[wlen] <= '9') {
            (void)devfs_remove_block_node(p);
        }
    }
}

/* Create a whole-disk block node and register mapping */
int devfs_create_block_node(const char *path, int device_id, uint32_t sectors) {
    return devfs_create_block_node_lba(path, device_id, 0, sectors);
}

/* Create a character device node and register mapping (e.g., /dev/fb0) */
int devfs_create_char_node(const char *path, void *driver_private) {
    unsigned long flags = 0;
    int count;
    if (!path || strlen(path) >= sizeof(dev_chars[0].path)) return -1;
    acquire_irqsave(&dev_chars_lock, &flags);
    count = __atomic_load_n(&dev_char_count, __ATOMIC_RELAXED);
    /* avoid duplicate registrations for same path: update driver_private if provided */
    for (int i = 0; i < count; i++) {
        if (strcmp(dev_chars[i].path, path) == 0) {
            if (driver_private)
                __atomic_store_n(&dev_chars[i].driver_private, driver_private, __ATOMIC_RELEASE);
            release_irqrestore(&dev_chars_lock, flags);
            return 0;
        }
    }
    if (count >= (int)(sizeof(dev_chars)/sizeof(dev_chars[0]))) {
        release_irqrestore(&dev_chars_lock, flags);
        return -1;
    }
    strcpy(dev_chars[count].path, path);
    __atomic_store_n(&dev_chars[count].driver_private, driver_private, __ATOMIC_RELAXED);
    __atomic_store_n(&dev_char_count, count + 1, __ATOMIC_RELEASE);
    release_irqrestore(&dev_chars_lock, flags);
    return 0;
}

/* helper: find block index by path */
int devfs_find_block_by_path(const char *path) {
    if (!path || !path[0]) return -1;
    for (int i = 0; i < dev_block_count; i++) {
        if (!dev_blocks[i].path[0]) continue;
        if (strcmp(path, dev_blocks[i].path) == 0) return i;
    }
    return -1;
}

/* Return the underlying disk device_id for a block node path, or -1 if not found */
int devfs_get_device_id(const char *path) {
    int idx = devfs_find_block_by_path(path);
    if (idx < 0) return -1;
    return dev_blocks[idx].device_id;
}
