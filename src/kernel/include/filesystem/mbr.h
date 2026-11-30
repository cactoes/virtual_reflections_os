//==========================================
/// @file       mbr.h
/// @brief      
//==========================================

#pragma once

#ifndef MBR_H
#define MBR_H

#define MBR_BYTES                  512u
#define MBR_PARTITION_COUNT        4u
#define MBR_PARTITION_TABLE_OFFSET 446u
#define MBR_PARTITION_ENTRY_BYTES  16u

#define MBR_TYPE_EXTENDED          0x05u
#define MBR_TYPE_EXTENDED_LBA      0x0fu
#define MBR_TYPE_EXTENDED_LINUX    0x85u
#define MBR_TYPE_GPT_PROTECTIVE    0xeeu
#define MBR_TYPE_FAT32             0x0bu
#define MBR_TYPE_FAT32_LBA         0x0cu
#define MBR_TYPE_FAT32_HIDDEN      0x1bu
#define MBR_TYPE_FAT32_LBA_HIDDEN  0x1cu

#include "libtype.h"
#include "filesystem/block_device.h"

typedef struct __mbr_partition {
    block_device_t block;
    block_device_t* parent;
    u64 first_lba;
    u8 type;
} mbr_partition_t;

typedef struct __mbr_table {
    mbr_partition_t partitions[MBR_PARTITION_COUNT];
} mbr_table_t;

bool mbr_read(block_device_t* source, mbr_table_t* out);

#endif // MBR_H