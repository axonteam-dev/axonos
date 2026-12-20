#pragma once

#include <stdint.h>
#include <stddef.h>

#define DISK_MAX_DEVICES 16
#define DISK_SECTOR_SIZE 512

/* Linux-compatible errors returned by disk_flush(). */
#define DISK_ERR_IO          (-5)
#define DISK_ERR_BUSY        (-16)
#define DISK_ERR_UNSUPPORTED (-95)

/* Linux block majors used for /dev nodes and st_rdev. */
#define DISK_MAJOR_SD   8   /* SCSI/SATA disks (sdX) */
#define DISK_MAJOR_SR  11   /* SCSI CD-ROM (srN) */
#define DISK_MAJOR_HD   3   /* legacy IDE (hdN) — unused by modern paths */

typedef struct disk_ops {
	const char *name;
	int (*init)(void);
	int (*read)(int device_id, uint32_t lba, void *buf, uint32_t sectors);
	int (*write)(int device_id, uint32_t lba, const void *buf, uint32_t sectors);
	/* 0 on success; negative errno on failure or unsupported operation. */
	int (*flush)(int device_id);
} disk_ops_t;

int disk_register(disk_ops_t *ops);
int disk_count(void);
int disk_read_sectors(int device_id, uint32_t lba, void *buf, uint32_t sectors);
int disk_write_sectors(int device_id, uint32_t lba, const void *buf, uint32_t sectors);
int disk_flush(int device_id);
/* Flush devices written since their last successful barrier. Returns the first
 * error while still attempting the remaining devices. */
int disk_flush_dirty(void);
/*
 * Update part of a sector range without allowing another disk operation
 * between the read and write. The caller supplies a scratch buffer of
 * sectors * DISK_SECTOR_SIZE bytes.
 */
int disk_update_sectors(int device_id, uint32_t lba, void *scratch, uint32_t sectors,
                        size_t offset, const void *data, size_t length);

int disk_publish_sd(int device_id, uint32_t sectors);
int disk_publish_sr(int device_id, uint32_t sectors);
int disk_sd_index(int device_id);
int disk_sr_index(int device_id);

/* Linux rescan_partitions / ioctl(BLKRRPART): drop child nodes and re-read MBR/GPT. */
void disk_note_capacity(int device_id, uint32_t sectors);
int disk_get_capacity(int device_id, uint32_t *sectors);
int disk_reread_partitions(int device_id);
