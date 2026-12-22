#!/usr/bin/env python3
"""Exercise the PTY input discipline's control-character decisions."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "fs/virt/pty.c").read_text()
start = src.index("static size_t pty_input_from_master(")
end = src.index("\n}", start) + 2
program = r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#define TCS_IGNCR 0x80
#define TCS_ICRNL 0x100
#define TCS_INLCR 0x40
#define TCS_ISIG 1
#define TCS_ICANON 2
#define TCS_ECHO 8
#define TCS_ECHOE 16
#define TCS_NOFLSH 0x80
#define TCS_VINTR 0
#define TCS_VQUIT 1
#define TCS_VERASE 2
#define TCS_VKILL 3
#define TCS_VSUSP 10
#define PKT_FLUSHREAD 1
#define PKT_FLUSHWRITE 2
struct pty_ring { int count; };
struct pty_pair { uint32_t term_iflag, term_lflag; unsigned char term_cc[19];
    int fg_pgrp, controlling_sid; struct pty_ring m2s, s2m; };
static int signal_count, signal_group, signal_sid, signal_number, packets, echoes;
static void pty_ring_flush(struct pty_ring *r) { r->count = 0; }
static void pty_packet_signal(struct pty_pair *p, int flags) { (void)p; packets |= flags; }
static int process_signal_tty_pgrp(int g, int sid, int sig) {
    signal_count++; signal_group=g; signal_sid=sid; signal_number=sig; return 1;
}
static void pty_echo_char(struct pty_pair *p, unsigned char c) { (void)p; (void)c; echoes++; }
static int pty_ring_erase_last(struct pty_ring *r) { if (!r->count) return 0; r->count--; return 1; }
static size_t pty_ring_free(struct pty_ring *r) { return r->count < 100 ? 100 - r->count : 0; }
static size_t pty_ring_write(struct pty_ring *r, const char *s, size_t n) { (void)s; r->count += (int)n; return n; }
""" + src[start:end] + r"""
int main(void) {
    struct pty_pair p = {.term_lflag=TCS_ISIG|TCS_ECHO, .fg_pgrp=42, .controlling_sid=12};
    p.term_cc[TCS_VINTR] = 3; p.term_cc[TCS_VQUIT] = 28; p.term_cc[TCS_VSUSP] = 26;
    p.m2s.count=2; p.s2m.count=3;
    assert(pty_input_from_master(&p, "\003", 1) == 1);
    assert(signal_count==1 && signal_group==42 && signal_sid==12 && signal_number==2);
    assert(p.m2s.count==0 && p.s2m.count==0 && packets==3 && echoes==1);
    p.term_lflag |= TCS_NOFLSH; p.m2s.count=2; p.s2m.count=3; packets=0;
    assert(pty_input_from_master(&p, "\034", 1)==1 && signal_number==3);
    assert(p.m2s.count==2 && p.s2m.count==3 && packets==0);
    assert(pty_input_from_master(&p, "\032", 1)==1 && signal_number==20);
    p.term_lflag &= ~TCS_ISIG;
    assert(pty_input_from_master(&p, "\003", 1)==1 && p.m2s.count==3 && signal_count==3);
    p.term_lflag |= TCS_ISIG; p.term_cc[TCS_VINTR]=0;
    assert(pty_input_from_master(&p, "\000", 1)==1 && p.m2s.count==4 && signal_count==3);
}
"""
with tempfile.TemporaryDirectory(prefix="axon-pty-signal-", dir="/tmp/opencode") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: PTY VINTR/VQUIT/VSUSP, NOFLSH and disabled ISIG")
