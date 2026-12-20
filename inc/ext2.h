#ifndef INC_EXT2_H
#define INC_EXT2_H

#include <stdint.h>
#include <stddef.h>
#include <fs.h>
#include <stat.h>

/* Superblock (at offset 1024 bytes) */
struct ext2_super_block {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    uint32_t s_log_frag_size;
    uint32_t s_blocks_per_group;
    uint32_t s_frags_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
};

struct ext2_inode {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks;
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl;
    uint32_t i_faddr;
    uint8_t i_frag;
    uint8_t i_fsize;
    uint16_t i_osd2_pad;
    uint16_t i_uid_high;
    uint16_t i_gid_high;
    uint32_t i_osd2_reserved;
};

struct ext2_dir_entry {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t name_len;
    uint8_t file_type;
};

#define EXT2_FT_UNKNOWN  0
#define EXT2_FT_REG_FILE 1
#define EXT2_FT_DIR      2
#define EXT2_FT_CHRDEV   3
#define EXT2_FT_BLKDEV   4
#define EXT2_FT_SYMLINK  7

#define EXT2_SUPER_MAGIC 0xEF53

struct ext2_statfs_info {
    uint64_t blocks, free_blocks, available_blocks, files, free_files;
    uint32_t block_size;
};

int ext2_mount_from_memory(void *image, size_t size);
void ext2_ls_root(void);
int ext2_read_file_root(const char *name, void *out_buf, size_t buf_size);

int ext2_register(void);
int ext2_unregister(void);
int ext2_probe_and_mount_geom(int device_id, uint32_t start_lba, uint32_t sectors);
void ext2_unmount_cleanup(void);
struct fs_driver *ext2_get_driver(void);
int ext2_fill_stat(struct fs_file *file, struct stat *st);
int ext2_ftruncate(struct fs_file *file, off_t length);
int ext2_symlink(const char *path, const char *target, uint32_t uid, uint32_t gid);
int ext2_fchmod_file(struct fs_file *file, mode_t mode);
int ext2_fchown_file(struct fs_file *file, uint32_t uid, uint32_t gid);
int ext2_statfs(struct ext2_statfs_info *out);
int ext2_sync_mount(void);
int ext2_has_open_files(void);

#endif /* INC_EXT2_H */
