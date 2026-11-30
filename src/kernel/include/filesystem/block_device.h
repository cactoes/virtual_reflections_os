//==========================================
/// @file       block_device.h
/// @brief      
//==========================================

#pragma once

#ifndef BLOCK_DEVICE_H
#define BLOCK_DEVICE_H

#define BLOCK_U64_MAX ((u64)-1)

#include "libtype.h"

typedef struct __block_device block_device_t;

typedef struct __block_vtable {
    bool(*read_blocks)(block_device_t* device, u64 lba, u32 count, void* buffer);
} block_vtable_t;

struct __block_device {
    u32 logical_block_size;
    u64 block_count;
    const block_vtable_t* vtable;
    void* private_data;
};

bool block_get_size_bytes(const block_device_t* device, u64* out);
bool block_device_init(block_device_t* device, u32 block_size, u64 block_count, const block_vtable_t* vtable, void* private_data);
bool block_read(block_device_t* device, u64 lba, u32 count, void* buffer);
bool block_read_bytes(block_device_t* device, u64 offset, void* buffer, u64 size);

#endif // BLOCK_DEVICE_H