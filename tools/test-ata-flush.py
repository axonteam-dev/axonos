#!/usr/bin/env python3
"""Exercise ATA flush command selection, completion and failures with fake ports."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / "drv/disk/ata.c").read_text()
start = src.index("static int ata_pio_flush(")
end = src.index("\n}\n", start) + 3
select_start = src.index("static uint8_t ata_flush_command_from_ident(")
select_end = src.index("\n}\n", select_start) + 3
assert "ops->flush = ata_pio_flush;" in src
assert "identbuf[83]" in src
program = r'''
#include <assert.h>
#include <stdint.h>
#define DISK_ERR_IO (-5)
#define DISK_ERR_UNSUPPORTED (-95)
#define ATA_REG_DEVSEL(base) ((base) + 6)
#define ATA_REG_STATUS(base) ((base) + 7)
#define ATA_REG_COMMAND(base) ((base) + 7)
#define ATA_SR_BSY 0x80
#define ATA_SR_DF 0x20
#define ATA_SR_DRQ 0x08
#define ATA_SR_ERR 0x01
#define ATA_CMD_FLUSH_CACHE 0xe7
#define ATA_CMD_FLUSH_CACHE_EXT 0xea
typedef struct { uint16_t io_base, ctrl_base; int is_slave, exists; uint8_t flush_command; } ata_device_t;
static ata_device_t ata_devices[2];
static int ata_device_count = 1, ready_error, commands, select_value, complete_status, busy_reads;
static int issued;
static int ata_wait_ready(uint16_t io, uint16_t ctrl, int timeout) {
    (void)io; (void)ctrl; (void)timeout; return ready_error;
}
static void ata_io_delay(uint16_t ctrl) { (void)ctrl; }
static void outb(uint16_t port, uint8_t value) {
    if (port == 0x1f6) select_value = value;
    else { assert(port == 0x1f7); commands++; issued = value; }
}
static uint8_t inb(uint16_t port) {
    assert(port == 0x1f7);
    if (!issued) return 0x40;
    if (busy_reads-- > 0) return ATA_SR_BSY;
    return complete_status;
}
''' + src[start:end] + src[select_start:select_end] + r'''
int main(void) {
    assert(ata_flush_command_from_ident(0x0000) == 0);
    assert(ata_flush_command_from_ident(0xffff) == 0);
    assert(ata_flush_command_from_ident(0x4000) == 0);
    assert(ata_flush_command_from_ident(0x5000) == 0xe7);
    assert(ata_flush_command_from_ident(0x6000) == 0xea);
    assert(ata_flush_command_from_ident(0x7000) == 0xea);
    ata_devices[0] = (ata_device_t){.io_base=0x1f0, .ctrl_base=0x3f6, .exists=1, .is_slave=1};
    assert(ata_pio_flush(-1) == DISK_ERR_IO);
    assert(ata_pio_flush(1) == DISK_ERR_IO);
    assert(ata_pio_flush(0) == DISK_ERR_UNSUPPORTED && commands == 0);
    ata_devices[0].flush_command=0xe7;
    ready_error=1;
    assert(ata_pio_flush(0) == DISK_ERR_IO && commands == 0);
    ready_error=0; complete_status=0x40; busy_reads=3;
    assert(ata_pio_flush(0) == 0 && issued == 0xe7 && select_value == 0xf0);
    issued=0; ata_devices[0].flush_command=0xea; complete_status=0x41;
    assert(ata_pio_flush(0) == DISK_ERR_IO && issued == 0xea);
    issued=0; complete_status=0xff;
    assert(ata_pio_flush(0) == DISK_ERR_IO);
    issued=0; complete_status=0x40; busy_reads=500001;
    assert(ata_pio_flush(0) == DISK_ERR_IO);
}
'''
with tempfile.TemporaryDirectory(prefix="ata-flush-", dir="/tmp/opencode") as tmp:
    source, binary = Path(tmp) / "test.c", Path(tmp) / "test"
    source.write_text(program)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: ATA flush issues a supported command and fails closed")
