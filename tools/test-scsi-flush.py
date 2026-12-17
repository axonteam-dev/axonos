#!/usr/bin/env python3
"""Verify that SCSI disk flush submits a SYNCHRONIZE CACHE command."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
program = r'''
#include <assert.h>
#include <stdio.h>
#include "drv/disk/scsi_core.c"

static int transport_result;
static int calls;

static int execute_command(void *private_data, const uint8_t *cdb, size_t cdb_length,
                           void *data, size_t data_length, int direction)
{
    assert(private_data == &calls);
    assert(cdb_length == 10);
    assert(cdb[0] == SCSI_SYNCHRONIZE_CACHE_10);
    assert(data == NULL && data_length == 0);
    assert(direction == SCSI_DATA_NONE);
    calls++;
    return transport_result;
}

int main(void)
{
    static const scsi_transport_ops_t transport = {
        .execute_command = execute_command,
    };
    g_luns[0].in_use = 1;
    g_luns[0].disk_id = 3;
    g_luns[0].ops = &transport;
    g_luns[0].transport_priv = &calls;

    assert(scsi_disk_flush(3) == 0);
    assert(calls == 1);
    transport_result = -1;
    assert(scsi_disk_flush(3) == DISK_ERR_IO);
    assert(calls == 2);
    assert(scsi_disk_flush(4) == DISK_ERR_IO);
    puts("PASS: SCSI flush command and error propagation");
}
'''

with tempfile.TemporaryDirectory(prefix="axon-scsi-flush-", dir="/tmp/opencode") as tmp:
    directory = Path(tmp)
    source = directory / "test.c"
    executable = directory / "test"
    source.write_text(program)
    subprocess.run(
        ["cc", "-std=gnu11", "-O2", "-ffunction-sections", "-fdata-sections",
         "-I", str(root), "-I", str(root / "inc"), str(source),
         "-Wl,--gc-sections", "-o", str(executable)],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
