//==========================================
/// @file       fat32.h
/// @brief      
//==========================================

#pragma once
#ifndef FILESYSTEM_FAT32_H
#define FILESYSTEM_FAT32_H

#define FAT32_BOOT_BYTES              512u
#define FAT32_DIR_ENTRY_BYTES         32u
#define FAT32_MIN_CLUSTERS            65525u
#define FAT32_CLUSTER_MASK            0x0fffffffu
#define FAT32_CLUSTER_RESERVED_MIN    0x0ffffff0u
#define FAT32_CLUSTER_EOC_MIN         0x0ffffff8u
#define FAT32_MAX_CLUSTERS            (FAT32_CLUSTER_RESERVED_MIN - 2u)

#define FAT32_ATTR_VOLUME_ID          0x08u
#define FAT32_ATTR_DIRECTORY          0x10u
#define FAT32_ATTR_LFN                0x0fu
#define FAT32_ENTRY_DELETED           0xe5u
#define FAT32_LFN_LAST                0x40u
#define FAT32_LFN_MAX_ENTRIES          20u
#define FAT32_LFN_UNITS_PER_ENTRY      13u
#define FAT32_LFN_MAX_UNITS            255u

#include "libtype.h"
#include "filesystem/block_device.h"
#include "filesystem/vfs.h"

typedef struct __fat32_node fat32_node_t;

typedef struct __fat32_layout {
    u32 bytes_per_sector;
    u32 sectors_per_cluster;
    u32 bytes_per_cluster;
    u32 first_fat_sector;
    u32 sectors_per_fat;
    u32 first_data_sector;
    u32 root_cluster;
    u32 cluster_count;
} fat32_layout_t;

typedef struct __fat32_fsdata {
    block_device_t* block_device;
    fat32_layout_t layout;
    u64 volume_size_bytes;
    u64 next_ino;
    fat32_node_t* allocated;
    fat32_node_t* root_node;
} fat32_fsdata_t;

struct __fat32_node {
    vfs_inode_t inode;
    u32 first_cluster;
    u64 dir_record_offset;
    fat32_node_t* next_allocated;
};

typedef struct __fat32_entry {
    char name[VFS_MAX_NAME];
    char short_name[13];
    u32 first_cluster;
    u32 size;
    u64 record_offset;
    bool is_directory;
} fat32_entry_t;

typedef struct __fat32_lfn {
    u16 units[FAT32_LFN_MAX_ENTRIES * FAT32_LFN_UNITS_PER_ENTRY];
    u8 checksum;
    u8 expected;
    u8 count;
    bool active;
} fat32_lfn_t;

bool fat32_create(block_device_t* source, vfs_superblock_t** out);
void fat32_destroy_unmounted(vfs_superblock_t* sb);

vfs_inode_t* fat32_find(vfs_inode_t* dir, const char* name);
u64 fat32_read(vfs_inode_t* inode, u64 offset, void* buffer, u64 size);
bool fat32_readdir(vfs_inode_t* dir, u64 index, vfs_dirent_t* out);

#endif