#!/usr/bin/env python3
"""Verify an uncertain NVMe command quarantines its queue and bounce buffer."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define NVME_POLL_ITERATIONS 3
#include "drv/disk/nvme.c"

static nvme_sqe_t sq[NVME_IO_DEPTH];
static nvme_cqe_t cq[NVME_IO_DEPTH];
static int mode, kicks;
void klogprintf(const char *fmt, ...) { (void)fmt; }
void mmio_write32(volatile void *base, size_t offset, uint32_t value) {
    (void)base; (void)value;
    if (offset != NVME_REG_DBS + 8) return;
    kicks++;
    if (mode == 0) return;
    cq[0].cid = mode == 2 ? 99 : (uint16_t)(sq[0].cdw0 >> 16);
    cq[0].status = 1;
}
uint64_t virt_to_phys(uint64_t va) { return va; }
static void reset(void) {
    memset(g_nvme, 0, sizeof(g_nvme));
    memset(sq, 0, sizeof(sq)); memset(cq, 0, sizeof(cq));
    g_nvme[0].used = 1; g_nvme[0].lba_size = 512; g_nvme[0].sectors = 10;
    g_nvme[0].io_sq = sq; g_nvme[0].io_cq = cq;
    g_nvme[0].io_cq_phase = 1; g_nvme[0].io_qid = 1; g_nvme[0].db_stride = 4;
    kicks = 0;
}
int main(void) {
    unsigned char bounce[512], data[512];
    reset(); mode = 1; g_nvme[0].nsid = 7;
    assert(nvme_flush(0) == 0);
    assert((sq[0].cdw0 & 0xff) == NVME_NVM_OPC_FLUSH && sq[0].nsid == 7);
    reset(); mode = 1; g_nvme[0].io_bounce = bounce;
    assert(nvme_rw(0, 0, data, 1, 0) == 0);
    assert(!g_nvme[0].queue_failed);
    reset(); mode = 2; g_nvme[0].io_bounce = bounce;
    assert(nvme_rw(0, 0, data, 1, 0) == -1);
    assert(g_nvme[0].queue_failed);
    reset(); mode = 0; g_nvme[0].io_bounce = bounce;
    memset(bounce, 0x11, sizeof(bounce)); memset(data, 0x22, sizeof(data));
    assert(nvme_rw(0, 0, data, 1, 0) == -1);
    assert(g_nvme[0].queue_failed && kicks == 1);
    assert(nvme_rw(0, 0, data, 1, 1) == -1);
    assert(kicks == 1 && bounce[0] == 0x11);
    puts("PASS: NVMe queue and bounce buffer quarantined after uncertain completion");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-nvme-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    test = tmp / "test.c"
    test.write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-ffunction-sections",
                    "-fdata-sections", "-I", str(root), "-I", str(root / "inc"),
                    str(test), "-Wl,--gc-sections", "-o", str(tmp / "test")],
                   check=True)
    subprocess.run([str(tmp / "test")], check=True)
