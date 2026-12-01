//==========================================
/// @file       iso9660.h
/// @brief
//==========================================

#pragma once
#ifndef ISO9660_H
#define ISO9660_H

#define ISO9660_DESCRIPTOR_SIZE       2048u
#define ISO9660_DESCRIPTOR_START_BYTE (16ull * 2048ull)
#define ISO9660_STANDARD_IDENTIFIER   "CD001"
#define ISO9660_DESCRIPTOR_VERSION    1u

#define ISO9660_FLAG_DIRECTORY        0x02u
#define ISO9660_FLAG_MULTI_EXTENT     0x80u

#define ISO9660_RR_MAX_CE           16u
#define ISO9660_RR_MAX_CE_BYTES     65536u

#include "libtype.h"
#include "libdef.h"
#include "filesystem/vfs.h"
#include "filesystem/block_device.h"

typedef enum __iso9660_volume_type {
    ISO9660_BOOT_RECORD = 0,
    ISO9660_PRIMARY_VOLUME_DESCRIPTOR = 1,
    ISO9660_SUPPLEMENTARY_VOLUME_DESCRIPTOR = 2,
    ISO9660_VOLUME_PARTITION_DESCRIPTOR = 3,
    ISO9660_VOLUME_DESCRIPTOR_SET_TERMINATOR = 255
} iso9660_volume_type_t;

typedef struct __iso9660_both_u16 {
    u16 le;
    u16 be;
} __packed iso9660_both_u16_t;

typedef struct __iso9660_both_u32 {
    u32 le;
    u32 be;
} __packed iso9660_both_u32_t;

typedef struct __iso9660_volume_header {
    u8 type;
    char identifier_raw[5];
    u8 version;
} __packed iso9660_volume_header_t;

typedef struct __iso9660_volume_descriptor {
    iso9660_volume_header_t header;
    u8 data[2041];
} __packed iso9660_volume_descriptor_t;

typedef struct __iso9660_volume_boot_record {
    iso9660_volume_header_t header;
    char boot_system_identifier_raw[32];
    char boot_identifier_raw[32];
    u8 boot_system_use[1977];
} __packed iso9660_volume_boot_record_t;

typedef struct __iso9660_dir_record {
    u8 length;
    u8 ext_attr_length;
    iso9660_both_u32_t extent_lba;
    iso9660_both_u32_t data_length;
    u8 recording_date[7];
    u8 file_flags;
    u8 file_unit_size;
    u8 interleave_gap_size;
    iso9660_both_u16_t volume_sequence_number;
    u8 name_len;
    char name[];
} __packed iso9660_dir_record_t;

typedef struct __iso9660_volume_primary_volume_descriptor {
    iso9660_volume_header_t header;
    u8 unused0;
    char system_identifier_raw[32];
    char volume_identifier_raw[32];
    u8 unused1[8];
    iso9660_both_u32_t volume_space_size;
    u8 unused2[32];
    iso9660_both_u16_t volume_set_size;
    iso9660_both_u16_t volume_sequence_number;
    iso9660_both_u16_t logical_block_size;
    iso9660_both_u32_t path_table_size;
    u32 location_path_table_lba_le;
    u32 location_path_table_optional_lba_le;
    u32 location_path_table_lba_be;
    u32 location_path_table_optional_lba_be;
    u8 directory_entry_root[34];
    char volume_set_identifier_raw[128];
    char publisher_identifier_raw[128];
    char data_preparer_identifier_raw[128];
    char application_identifier_raw[128];
    char copyright_file_identifier_raw[37];
    char abstract_file_identifier_raw[37];
    char bibliographic_file_identifier_raw[37];
    u8 creation_date[17];
    u8 modification_date[17];
    u8 expiration_date[17];
    u8 effective_date[17];
    u8 file_structure_version;
    u8 unused3;
    u8 application_used[512];
    u8 reserved[653];
} __packed iso9660_volume_primary_volume_descriptor_t;

typedef struct __iso9660_volume_descriptor_set_terminator {
    iso9660_volume_header_t header;
    u8 reserved[2041];
} __packed iso9660_volume_descriptor_set_terminator_t;

typedef struct __iso9660_susp_entry {
    char signature[2];
    u8 length;
    u8 version;
} __packed iso9660_susp_entry_t;

typedef struct __iso9660_node iso9660_node_t;

struct __iso9660_node {
    vfs_inode_t inode;
    u64 data_offset;
    u64 dir_record_offset;
    iso9660_node_t* next_allocated;
};

typedef struct __iso9660_entry {
    char name[VFS_MAX_NAME];
    char raw_name[VFS_MAX_NAME];
    u64 data_offset;
    u64 size;
    u64 record_offset;
    vfs_type_t type;
    u8 flags;
} iso9660_entry_t;

typedef struct __iso9660_fsdata {
    block_device_t* block_device;
    u32 logical_block_size;
    u64 volume_size_bytes;
    u64 next_ino;

    bool rock_ridge;
    u8 susp_skip;

    iso9660_node_t* root_node;
    iso9660_node_t* allocated;
    iso9660_volume_primary_volume_descriptor_t pvd;
} iso9660_fsdata_t;

typedef struct {
    char name[VFS_MAX_NAME];
    u32 length;
    bool present;
    bool continued;
    bool identified;
} rr_result_t;

void iso9660_destroy_unmounted(vfs_superblock_t* sb);
bool iso9660_create(block_device_t* source, vfs_superblock_t** out);

#endif // ISO9660_H