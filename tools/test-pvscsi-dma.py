#!/usr/bin/env python3
"""Exercise PVSCSI DMA isolation and completion handling with a fake HBA."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#define PVSCSI_POLL_ITERATIONS 2
#include "drv/disk/pvscsi.c"

static pvscsi_rings_state_t state;
static pvscsi_req_desc_t requests[4];
static pvscsi_cmp_desc_t completions[4];
static unsigned char bounce[PVSCSI_BOUNCE_SIZE];
static int mode;
void klogprintf(const char *fmt, ...) { (void)fmt; }
void outportl(uint16_t port, uint32_t value) { (void)port; (void)value; assert(0); }
void mmio_write32(volatile void *base, size_t offset, uint32_t value) {
    (void)base; (void)offset; (void)value;
    if (mode == 0) return; /* No completion: timed out command still owns DMA. */
    pvscsi_req_desc_t *r = &requests[(state.reqProdIdx - 1) & 3];
    pvscsi_cmp_desc_t *c = &completions[state.cmpProdIdx & 3];
    assert(r->dataAddr == (r->dataLen ? g_pvscsi_bounce_pa : 0));
    if (r->flags == PVSCSI_FLAG_CMD_DIR_TOHOST)
        memset(bounce, 0x5a, r->dataLen);
    c->context = mode == 4 ? 9 : 1;
    c->dataLen = mode == 3 ? r->dataLen - 1 : mode == 6 ? 0 : r->dataLen;
    c->hostStatus = 0;
    c->scsiStatus = mode == 5 ? 2 : 0;
    state.cmpProdIdx++;
}
static void reset(void) {
    memset(&state, 0, sizeof(state));
    memset(requests, 0, sizeof(requests));
    memset(completions, 0, sizeof(completions));
    memset(bounce, 0, sizeof(bounce));
    g_rings_state = &state; g_req_ring = requests; g_cmp_ring = completions;
    g_req_mask = g_cmp_mask = 3;
    g_pvscsi_bounce = bounce; g_pvscsi_bounce_pa = 0x12345000;
    g_pvscsi_ready = 1; g_pvscsi_use_io = 0;
}
int main(void) {
    unsigned char data[512], cdb[10] = { SCSI_READ_10 };
    unsigned char flush[10] = { SCSI_SYNCHRONIZE_CACHE_10 };
    reset(); mode = 1;
    assert(pvscsi_execute_command(NULL, flush, sizeof(flush), NULL, 0, SCSI_DATA_NONE) == 0);
    reset(); mode = 1; memset(data, 0, sizeof(data));
    assert(pvscsi_execute_command(NULL, cdb, 10, data, sizeof(data), SCSI_DATA_IN) == 0);
    assert(data[0] == 0x5a && data[511] == 0x5a);
    reset(); mode = 6; memset(data, 0, sizeof(data));
    assert(pvscsi_execute_command(NULL, cdb, 10, data, sizeof(data), SCSI_DATA_IN) == 0);
    assert(data[0] == 0x5a && data[511] == 0x5a);
    reset(); mode = 3; memset(data, 0x33, sizeof(data));
    assert(pvscsi_execute_command(NULL, cdb, 10, data, sizeof(data), SCSI_DATA_IN) == -1);
    assert(data[0] == 0x33);
    reset(); mode = 5; memset(data, 0x33, sizeof(data));
    assert(pvscsi_execute_command(NULL, cdb, 10, data, sizeof(data), SCSI_DATA_IN) == -1);
    assert(data[0] == 0x33);
    reset(); mode = 4;
    assert(pvscsi_execute_command(NULL, cdb, 10, data, sizeof(data), SCSI_DATA_IN) == -1);
    assert(!g_pvscsi_ready);
    reset(); mode = 0; memset(data, 0x33, sizeof(data));
    assert(pvscsi_execute_command(NULL, cdb, 10, data, sizeof(data), SCSI_DATA_IN) == -1);
    assert(!g_pvscsi_ready);
    memset(bounce, 0xaa, sizeof(data)); /* Late controller DMA. */
    assert(data[0] == 0x33);
    mode = 1;
    assert(pvscsi_execute_command(NULL, cdb, 10, data, sizeof(data), SCSI_DATA_IN) == -1);
    puts("PASS: PVSCSI DMA isolation, short/error completion and timeout quarantine");
}
'''
with tempfile.TemporaryDirectory(prefix="axon-pvscsi-", dir="/tmp/opencode") as tmp:
    tmp = Path(tmp)
    test = tmp / "test.c"
    test.write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-O2", "-ffunction-sections",
                    "-fdata-sections", "-I", str(root), "-I", str(root / "inc"),
                    str(test), "-Wl,--gc-sections", "-o", str(tmp / "test")],
                   check=True)
    subprocess.run([str(tmp / "test")], check=True)
