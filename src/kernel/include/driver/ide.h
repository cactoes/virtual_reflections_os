//==========================================
/// @file       ide.h
/// @brief      amd64 based ide driver
//==========================================

#pragma once

#ifndef IDE_H
#define IDE_H

#define IDE_CHANNEL_COUNT               2u
#define IDE_DRIVES_PER_CHANNEL          2u
#define IDE_COMMAND_TIMEOUT_MS          5000u
#define IDE_ATAPI_CAPACITY_ATTEMPTS     3u
#define IDE_ATA_MAX_BLOCK_BYTES         65536u
#define IDE_ATAPI_MAX_BLOCK_BYTES       65534u

#define IDE_PRIMARY_IO                 0x1f0u
#define IDE_PRIMARY_CONTROL            0x3f6u
#define IDE_SECONDARY_IO               0x170u
#define IDE_SECONDARY_CONTROL          0x376u

#define IDE_REG_DATA                   0u
#define IDE_REG_FEATURES               1u
#define IDE_REG_SECTOR_COUNT           2u
#define IDE_REG_LBA_LOW                3u
#define IDE_REG_LBA_MID                4u
#define IDE_REG_LBA_HIGH               5u
#define IDE_REG_DEVICE                 6u
#define IDE_REG_STATUS_COMMAND         7u

#define IDE_STATUS_ERR                 0x01u
#define IDE_STATUS_DRQ                 0x08u
#define IDE_STATUS_DF                  0x20u
#define IDE_STATUS_BSY                 0x80u
#define IDE_CONTROL_NIEN               0x02u
#define IDE_CONTROL_SRST               0x04u
#define IDE_DEVICE_BASE                0xa0u
#define IDE_DEVICE_LBA                 0x40u

#define IDE_CMD_READ_SECTORS            0x20u
#define IDE_CMD_READ_SECTORS_EXT        0x24u
#define IDE_CMD_PACKET                  0xa0u
#define IDE_CMD_IDENTIFY_PACKET         0xa1u
#define IDE_CMD_IDENTIFY                0xecu
#define IDE_ATAPI_REQUEST_SENSE         0x03u
#define IDE_ATAPI_READ_CAPACITY         0x25u
#define IDE_ATAPI_READ10                0x28u

#define IDE_PACKET_REASON_COMMAND      0x01u
#define IDE_PACKET_REASON_DATA_IN      0x02u
#define IDE_PACKET_REASON_COMPLETE     0x03u

#define IDE_PCI_CLASS       0x01u
#define IDE_PCI_SUBCLASS    0x01u

#include "libtype.h"
#include "pcie.h"
#include "filesystem/block_device.h"
#include "sync/spinlock.h"

typedef struct __ide_channel {
    u16 io_base;
    u16 control_port;
    spinlock_t lock;
    bool available;
    bool failed;
} ide_channel_t;

typedef struct __ide_driver_ctx {
    pci_device_t pci;
    ide_channel_t channels[IDE_CHANNEL_COUNT];
    bool ready;
} ide_driver_ctx_t;

typedef struct __ide_device {
    ide_driver_ctx_t* ide_driver_ctx;
    ide_channel_t* channel;
    block_device_t block;
    u8 drive;
    u8 packet_bytes;
    bool is_atapi;
    bool lba48;
    bool ready;
    struct {
        char model[41];
        char serial[21];
        char firmware[9];
    } meta;
} ide_device_t;

typedef struct {
    u64 start;
    u32 cpu_id;
} ide_timeout_t;

typedef enum {
    IDE_PACKET_OK,
    IDE_PACKET_CHECK_CONDITION,
    IDE_PACKET_FAILED
} ide_packet_result_t;

bool is_ide_device(const pci_device_t* device);
bool ide_controller_init(const pci_device_t* pci, ide_driver_ctx_t* ctx);
bool ide_disk_init(ide_driver_ctx_t* ctx, u8 channel_index, u8 drive, ide_device_t* disk);
bool ide_read_blocks(block_device_t* block, u64 lba, u32 count, void* buffer);

#endif // IDE_H