#!/usr/bin/env python3
"""Exercise AHCI command completion, short transfers and fatal status."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "drv/disk/ahci.c"

void klogprintf(const char *fmt, ...) { (void)fmt; }
void pit_sleep_ms(uint32_t n) { (void)n; }
uint64_t virt_to_phys(uint64_t va) { return va; }
static hba_mem_t hba;
static hba_cmd_header_t headers[AHCI_MAX_SLOTS];
static int mode;
static void *complete(void *unused) {
    (void)unused;
    hba_port_t *port = &hba.ports[0];
    while (!(port->ci & 1)) __asm__ volatile("pause");
    headers[0].prdbc = mode == 1 ? 511 : 512;
    if (mode == 2) port->is = PxIS_HBFS;
    __asm__ volatile("" ::: "memory");
    port->ci = 0;
    return NULL;
}
static void check(int kind, int expected) {
    memset((void *)&hba, 0, sizeof(hba));
    memset(headers, 0, sizeof(headers));
    hba.ports[0].cmd = PxCMD_CR;
    ahci_port_state_t state = { .hba = &hba, .port_no = 0, .clb_mem = headers };
    pthread_t t;
    mode = kind;
    assert(!pthread_create(&t, NULL, complete, NULL));
    assert(ahci_issue_cmd(&state, 0, 512) == expected);
    assert(!pthread_join(t, NULL));
}
int main(void) {
    check(0, 0);
    check(1, -1);
    check(2, -1);
    hba.ports[0].cmd = PxCMD_ST | PxCMD_CR;
    assert(ahci_port_stop(&hba.ports[0]) == -1);
    puts("PASS: AHCI completion length, fatal errors and engine stop");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-ahci-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    test = tmp / "test.c"
    test.write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-pthread", "-ffunction-sections",
                    "-fdata-sections", "-I", str(root), "-I", str(root / "inc"),
                    str(test), "-Wl,--gc-sections", "-o", str(tmp / "test")],
                   check=True)
    subprocess.run([str(tmp / "test")], check=True, timeout=15)
