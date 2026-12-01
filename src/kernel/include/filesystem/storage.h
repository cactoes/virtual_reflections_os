//==========================================
/// @file       storage.h
/// @brief      
//==========================================

#pragma once

#ifndef STORAGE_H
#define STORAGE_H

#include "libtype.h"
#include "driver/nvme.h"
#include "driver/ide.h"
#include "filesystem/mbr.h"
#include "libarray.h"
#include "kbootinfo.h"

typedef struct __nvme_storage_state nvme_storage_state_t;
typedef struct __ide_storage_state ide_storage_state_t;

typedef struct __nvme_namespace_state {
    nvme_device_t disk;
    mbr_table_t mbr;
} nvme_namespace_state_t;

struct __nvme_storage_state {
    nvme_driver_ctx_t nvme;
    linked_list_head_t namespace_states; // nvme_namespace_state_t
    nvme_storage_state_t* next;
};

typedef struct __ide_disk_state {
    ide_device_t disk;
    mbr_table_t mbr;
} ide_disk_state_t;

struct __ide_storage_state {
    ide_driver_ctx_t ide;
    linked_list_head_t disk_states; // ide_disk_state_t
    struct __ide_storage_state* next;
};

typedef enum __storage_mount_result {
    STORAGE_NO_FILESYSTEM,
    STORAGE_MOUNTED,
    STORAGE_MOUNT_FAILED
} storage_mount_result_t;

bool mount_storage_devices(const dynamic_array_t* pci_devices);
bool remount_root(kboot_info_t* kboot_info);

#endif // STORAGE_H