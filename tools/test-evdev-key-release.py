#!/usr/bin/env python3
"""Exercise the actual PS/2-to-evdev decoder, including modifier release."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "drv/input/evdev.c").read_text()
start = source.index("static uint16_t atkbd_e0_to_key(")
end = source.index("\nvoid evdev_ps2_mouse_packet(", start)
program = r"""
#include <assert.h>
#include <stdint.h>
#include "uapi_linux_input.h"
#define EVDEV_KBD 0
#define BIT_WORD(n) ((n)/64)
#define BIT_MASK(n) (1UL << ((n)%64))
struct evdev_dev { unsigned long keybit[16], keystate[16]; int lock; };
static struct evdev_dev g_evdev[1];
static int g_evdev_ready = 1;
static uint8_t g_kbd_e0, g_kbd_e1skip;
static int last_key, last_value, key_events;
static void acquire_irqsave(int *lock, unsigned long *flags) { (void)lock; (void)flags; }
static void release_irqrestore(int *lock, unsigned long flags) { (void)lock; (void)flags; }
static void evdev_set_bit(unsigned long *p, unsigned n) { p[BIT_WORD(n)] |= BIT_MASK(n); }
static int evdev_test_bit(const unsigned long *p, unsigned n) { return !!(p[BIT_WORD(n)] & BIT_MASK(n)); }
static void evdev_queue(struct evdev_dev *d, uint16_t type, uint16_t code, int32_t value) {
    (void)d;
    if (type == EV_KEY) { last_key = code; last_value = value; key_events++; }
}
static void evdev_sync(struct evdev_dev *d) { (void)d; }
""" + source[start:end] + r"""
int main(void) {
    struct evdev_dev *d = &g_evdev[0];
    evdev_set_bit(d->keybit, 42);
    evdev_set_bit(d->keybit, 30);
    evdev_ps2_keyboard_byte(0x2a);
    assert(last_key == 42 && last_value == 1 && evdev_test_bit(d->keystate, 42));
    evdev_ps2_keyboard_byte(0xaa);
    assert(key_events == 2 && last_key == 42 && last_value == 0 && !evdev_test_bit(d->keystate, 42));
    evdev_ps2_keyboard_byte(0x1e);
    evdev_ps2_keyboard_byte(0x9e);
    assert(key_events == 4 && last_key == 30 && last_value == 0);
    evdev_ps2_keyboard_byte(0xfa);
    evdev_ps2_keyboard_byte(0xfe);
    assert(key_events == 4);
}
"""
with tempfile.TemporaryDirectory(prefix="axon-evdev-", dir="/tmp/opencode") as tmp:
    src, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    src.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(root / "inc"),
                    str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: evdev emits left Shift press and release")
