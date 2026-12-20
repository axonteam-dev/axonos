#!/usr/bin/env python3
"""Verify MPT request buffers are quarantined on uncertain completion."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define MPT_POLL_ITERS 3
#include "drv/disk/mptspi.c"

void klogprintf(const char *fmt, ...) { (void)fmt; }
void outportl(uint16_t port, uint32_t val) { (void)port; (void)val; assert(0); }
uint32_t inportl(uint16_t port) { (void)port; assert(0); return 0; }
int main(void) {
    uint32_t regs[64] = {0};
    mpt_dma_req_t req = {0};
    unsigned char sense[64] = {0}, bounce[512] = {0};
    unsigned char cdb[10] = {SCSI_WRITE_10}, data[512];
    unsigned char read_cdb[10] = {SCSI_READ_10}, read_data[512];
    unsigned char reply_pool[MPT_REPLY_FRAME_SIZE] __attribute__((aligned(16))) = {0};
    mpt_hba_t h = { .mmio = regs, .req = &req, .sense = sense,
                    .bounce = bounce, .bounce_pa = 0x1000, .req_pa = 0x2000,
                    .reply_sz = MPT_REPLY_FRAME_SIZE, .reply_depth = 1,
                    .reply_pool = reply_pool, .reply_pool_pa = 0x100000 };
    mpt_target_t target = { .hba = &h };
    mpt_scsi_io_reply_t *reply = (mpt_scsi_io_reply_t *)reply_pool;
    mpt_post_reply_frames(&h);
    assert(regs[MPT_REG_REP_Q / 4] == h.reply_pool_pa);
    memset(data, 0x55, sizeof(data));
    assert(mpt_execute(&target, cdb, 10, data, sizeof(data), SCSI_DATA_OUT) == -1);
    assert(h.queue_failed && bounce[0] == 0x55);
    memset(data, 0x77, sizeof(data));
    assert(mpt_execute(&target, cdb, 10, data, sizeof(data), SCSI_DATA_OUT) == -1);
    assert(bounce[0] == 0x55);

    h.queue_failed = 0; h.msg_ctx = 0;
    memset(reply_pool, 0, sizeof(reply_pool));
    reply->MessageContext = 1;
    reply->IOCStatus = MPI_IOCSTATUS_SUCCESS;
    reply->TransferCount = sizeof(data);
    regs[MPT_REG_ISTATUS / 4] = MPT_HIS_REPLY_INT;
    regs[MPT_REG_REP_Q / 4] = 0x80000000u | (h.reply_pool_pa >> 1);
    assert(mpt_execute(&target, read_cdb, 10, read_data, sizeof(read_data), SCSI_DATA_IN) == 0);
    assert(req.scsi_io.CDBLength == 10);
    assert(read_data[0] == 0 && read_data[sizeof(read_data) - 1] == 0);
    assert(regs[MPT_REG_REP_Q / 4] == h.reply_pool_pa);

    h.msg_ctx = 0;
    reply->MessageContext = 1;
    reply->IOCStatus = 0x0042;
    regs[MPT_REG_REP_Q / 4] = 0x80000000u | (h.reply_pool_pa >> 1);
    assert(mpt_execute(&target, cdb, 10, data, sizeof(data), SCSI_DATA_OUT) == -1);
    assert(!h.queue_failed);

    h.msg_ctx = 0;
    reply->MessageContext = 1;
    reply->IOCStatus = MPI_IOCSTATUS_SUCCESS;
    reply->TransferCount = sizeof(data) - 1;
    regs[MPT_REG_REP_Q / 4] = 0x80000000u | (h.reply_pool_pa >> 1);
    assert(mpt_execute(&target, cdb, 10, data, sizeof(data), SCSI_DATA_OUT) == -1);

    h.msg_ctx = 0;
    reply->MessageContext = 1;
    reply->TransferCount = sizeof(data);
    regs[MPT_REG_REP_Q / 4] = 0x80000000u | ((h.reply_pool_pa + 2) >> 1);
    assert(mpt_execute(&target, cdb, 10, data, sizeof(data), SCSI_DATA_OUT) == -1);
    assert(h.queue_failed);

    h.queue_failed = 0; h.msg_ctx = 0;
    regs[MPT_REG_REP_Q / 4] = 1;
    assert(mpt_execute(&target, cdb, 10, data, sizeof(data), SCSI_DATA_OUT) == 0);
    assert(!h.queue_failed);
    puts("PASS: MPT timeout quarantine and reply-frame completion validation");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-mptspi-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    test = tmp / "test.c"
    test.write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-ffunction-sections",
                    "-fdata-sections", "-I", str(root), "-I", str(root / "inc"),
                    str(test), "-Wl,--gc-sections", "-o", str(tmp / "test")],
                   check=True)
    subprocess.run([str(tmp / "test")], check=True)
